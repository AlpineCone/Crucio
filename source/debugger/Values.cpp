#include "debugger/Values.h"

#include "semantic/Module.h"
#include "syntax/Parser.h"
#include "text/Diagnostics.h"

#include <llvm/ADT/APFloat.h>
#include <llvm/ADT/APSInt.h>
#include <llvm/ADT/SmallString.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>

namespace crucio {

namespace {

constexpr uint64_t longestText = 300;
constexpr uint64_t longestPreview = 8;
constexpr uint64_t mostParts = 1000;

/// The name of a struct of the standard library, such as `List`. Empty for all others.
std::string_view libraryName(const Type* type) {
    if (!type->is(TypeKind::Struct) || type->structure->module == nullptr || !type->structure->module->isLibrary || type->structure->declaration == nullptr) {
        return "";
    }
    return type->structure->declaration->name.text;
}

const llvm::fltSemantics& formatOf(const Type* type) {
    switch (type->bits) {
    case 16: return llvm::APFloat::IEEEhalf();
    case 32: return llvm::APFloat::IEEEsingle();
    case 128: return llvm::APFloat::IEEEquad();
    default: return llvm::APFloat::IEEEdouble();
    }
}

void appendLetter(std::string& text, uint32_t letter, char quote) {
    switch (letter) {
    case '\n': text += "\\n"; return;
    case '\t': text += "\\t"; return;
    case '\r': text += "\\r"; return;
    case 0: text += "\\0"; return;
    case '\\': text += "\\\\"; return;
    default: break;
    }
    if (letter == static_cast<unsigned char>(quote)) {
        text += '\\';
    }
    if (letter < 0x20 || letter == 0x7F) {
        text += std::format("\\x{:02X}", letter);
    } else if (letter < 0x80) {
        text += static_cast<char>(letter);
    } else if (letter < 0x800) {
        text += {static_cast<char>(0xC0 | letter >> 6), static_cast<char>(0x80 | (letter & 63))};
    } else if (letter < 0x10000) {
        text += {static_cast<char>(0xE0 | letter >> 12), static_cast<char>(0x80 | (letter >> 6 & 63)), static_cast<char>(0x80 | (letter & 63))};
    } else {
        text += {static_cast<char>(0xF0 | (letter >> 18 & 7)), static_cast<char>(0x80 | (letter >> 12 & 63)), static_cast<char>(0x80 | (letter >> 6 & 63)),
                 static_cast<char>(0x80 | (letter & 63))};
    }
}

std::string inQuotes(const std::string& text, bool isCut) {
    std::string result = "\"";
    for (const char letter : text) {
        if (static_cast<unsigned char>(letter) >= 0x80) {
            result += letter; // A part of a longer one.
        } else {
            appendLetter(result, static_cast<unsigned char>(letter), '"');
        }
    }
    return result + (isCut ? "…\"" : "\"");
}

/// How the declaration calls some data of a variant.
std::string payloadName(const Type* type, const Variant& variant, size_t item) {
    const EnumDecl* declaration = (variant.origin != nullptr ? variant.origin : type)->enumeration->declaration;
    for (const Node* member : declaration != nullptr ? declaration->members : List<Node*>()) {
        const auto* one = as<VariantDecl>(member);
        if (one != nullptr && one->name.text == variant.name && item < one->payload.size() && one->payload[item].name) {
            return std::string(one->payload[item].name.text);
        }
    }
    return std::to_string(item);
}

/// Whether a type is a plain number in memory.
bool isPlain(const Type* type) {
    return type->is(TypeKind::Bool) || type->is(TypeKind::Integer) || type->is(TypeKind::Float) || type->is(TypeKind::Character) ||
           (type->is(TypeKind::Enum) && !type->enumeration->hasPayload);
}

} // namespace

// ---------------------------------------------------------------- memory

uint64_t Values::sizeOf(const Type* type) {
    const std::optional<TypeLayouts::Layout> layout = layouts.of(type);
    return layout ? layout->size : 0;
}

bool Values::fetch(const DebugValue& value, void* to, size_t size, uint64_t offset) {
    if (!value.bytes.empty()) {
        if (offset + size > value.bytes.size()) {
            return false;
        }
        std::memcpy(to, value.bytes.data() + offset, size);
        return true;
    }
    return value.address != 0 && control.read(value.address + offset, to, size);
}

uint64_t Values::word(const DebugValue& value, uint64_t offset) {
    uint64_t result = 0;
    return fetch(value, &result, sizeof result, offset) ? result : 0;
}

DebugValue Values::inside(const DebugValue& value, const Type* type, uint64_t offset) {
    DebugValue result{.type = type};
    if (value.bytes.empty()) {
        result.address = value.address + offset;
    } else {
        const uint64_t size = std::min<uint64_t>(sizeOf(type), value.bytes.size() - std::min<uint64_t>(offset, value.bytes.size()));
        const auto begin = value.bytes.begin() + static_cast<ptrdiff_t>(value.bytes.size() - size > offset ? offset : value.bytes.size() - size);
        result.bytes.assign(begin, begin + static_cast<ptrdiff_t>(size));
    }
    return result;
}

DebugValue Values::field(const DebugValue& value, std::string_view name) {
    if (value.type != nullptr && value.type->is(TypeKind::Struct)) {
        const List<Field> fields = value.type->structure->fields;
        for (size_t i = 0; i < fields.size(); ++i) {
            if (fields[i].name == name) {
                if (fields[i].bitCount != 0) {
                    // It has no address of its own.
                    uint8_t raw[17] = {};
                    fetch(value, raw, (fields[i].firstBit + fields[i].bitCount + 7) / 8, fields[i].offset);
                    llvm::APInt bits(136, llvm::ArrayRef<uint64_t>({0, 0, 0}));
                    for (unsigned byte = 0; byte < 17; ++byte) {
                        bits.insertBits(raw[byte], byte * 8, 8);
                    }
                    const llvm::APInt part = bits.extractBits(fields[i].bitCount, fields[i].firstBit);
                    const llvm::APInt whole = fields[i].type->isSigned ? part.sext(128) : part.zext(128);
                    DebugValue result{.type = fields[i].type};
                    result.bytes.resize(sizeOf(fields[i].type));
                    std::memcpy(result.bytes.data(), whole.getRawData(), std::min<size_t>(result.bytes.size(), 16));
                    return result;
                }
                return inside(value, fields[i].type, layouts.offsetOf(value.type, i));
            }
        }
    }
    return {};
}

DebugValue Values::at(const Row& row, uint64_t index) {
    const DebugValue whole{.type = row.element, .address = row.address, .bytes = row.bytes};
    return inside(whole, row.element, index * sizeOf(row.element));
}

std::optional<Values::Row> Values::rowOf(const DebugValue& value) {
    const Type* type = value.type;
    if (type->isRow()) {
        return Row{type->element, value.address, type->length, value.bytes};
    }
    if (type->is(TypeKind::Slice)) {
        return Row{type->element, word(value), word(value, 8)};
    }
    const std::string_view name = libraryName(type);
    if (name == "List") {
        const DebugValue storage = field(value, "storage");
        return Row{storage.type->element, word(storage), word(field(value, "usedCount"))};
    }
    if (name == "Set") {
        return rowOf(field(field(value, "map"), "keyList"));
    }
    if (name == "TextList") {
        return rowOf(field(value, "copies"));
    }
    return std::nullopt;
}

std::optional<DebugValue> Values::content(const DebugValue& value) {
    const Type* type = value.type;
    if (type->is(TypeKind::Pointer)) {
        const uint64_t address = word(value);
        return address != 0 ? std::optional(DebugValue{.type = type->element, .address = address}) : std::nullopt;
    }
    if (type->is(TypeKind::Optional)) {
        uint8_t isPresent = 0;
        if (type->isNullable() ? word(value) != 0 : fetch(value, &isPresent, 1, layouts.flagOffset(type)) && isPresent != 0) {
            return inside(value, type->element, 0);
        }
    }
    if (type->is(TypeKind::Result)) {
        uint8_t hasFailed = 1;
        if (fetch(value, &hasFailed, 1, layouts.flagOffset(type)) && hasFailed == 0) {
            return inside(value, type->element, 0);
        }
    }
    return std::nullopt;
}

const Variant* Values::variantOf(const DebugValue& value) {
    const EnumInfo& info = *value.type->enumeration;
    uint64_t tag = 0;
    const size_t size = std::min<uint64_t>(sizeOf(info.tag), sizeof tag);
    if (!fetch(value, &tag, size)) {
        return nullptr;
    }
    for (const Variant& variant : info.variants) {
        const uint64_t known = variant.value->extOrTrunc(64).getZExtValue();
        if ((known ^ tag) << (64 - size * 8) == 0) {
            return &variant;
        }
    }
    return nullptr;
}

std::optional<std::string> Values::textOf(const DebugValue& value, uint64_t limit) {
    const DebugValue letters = libraryName(value.type) == "TextBuilder" ? field(value, "letters") : value;
    const bool isText = letters.type->is(TypeKind::Slice) || libraryName(letters.type) == "List";
    const std::optional<Row> row = isText ? rowOf(letters) : std::nullopt;
    if (!row || !row->element->is(TypeKind::Character) || row->element->bits != 8) {
        return std::nullopt;
    }
    std::string text(std::min(row->count, limit), '\0');
    if (!text.empty() && !control.read(row->address, text.data(), text.size())) {
        return std::nullopt;
    }
    return text;
}

// ---------------------------------------------------------------- showing

std::string Values::showNumber(const DebugValue& value) {
    const Type* type = value.type;
    uint64_t raw[2] = {};
    if (!fetch(value, raw, std::min<uint64_t>(sizeOf(type), sizeof raw))) {
        return "(not readable)";
    }
    if (value.isAddress) {
        return std::format("0x{:x}", raw[0]);
    }
    if (type->is(TypeKind::Bool)) {
        return (raw[0] & 0xFF) != 0 ? "true" : "false";
    }
    if (type->is(TypeKind::Character)) {
        std::string text = "'";
        const auto letter = static_cast<uint32_t>(type->bits == 8 ? raw[0] & 0xFF : raw[0]);
        if (type->bits == 8 && letter >= 0x80) {
            text += std::format("\\x{:02X}", letter);
        } else {
            appendLetter(text, letter, '\'');
        }
        return text + "'";
    }
    const llvm::APInt bits(type->bits, llvm::ArrayRef<uint64_t>(raw, type->bits > 64 ? 2 : 1));
    llvm::SmallString<64> text;
    if (type->is(TypeKind::Float)) {
        const llvm::APFloat number(formatOf(type), bits);
        number.toString(text, 0, 5);
        if (llvm::StringRef(text).find_first_of(".EIN") == llvm::StringRef::npos) {
            text += ".0";
        }
    } else {
        bits.toString(text, 10, type->isSigned);
    }
    return std::string(text);
}

std::string Values::showRow(const Row& row, int depth) {
    if (depth <= 0) {
        return row.count == 0 ? "[]" : std::format("[{} elements]", row.count);
    }
    std::string text = "[";
    for (uint64_t i = 0; i < std::min(row.count, longestPreview); ++i) {
        text += (i > 0 ? ", " : "") + show(at(row, i), depth - 1);
    }
    return text + (row.count > longestPreview ? std::format(", … {} elements]", row.count) : "]");
}

std::string Values::showEnum(const DebugValue& value, int depth) {
    const Variant* variant = variantOf(value);
    if (variant == nullptr) {
        // An integer that stands for none of the names, as C allows.
        DebugValue tag = value;
        tag.type = value.type->enumeration->tag;
        return showNumber(tag);
    }
    std::string text = std::format(".{}", variant->name);
    if (!variant->payload.empty()) {
        text += '(';
        for (size_t i = 0; i < variant->payload.size(); ++i) {
            text += (i > 0 ? ", " : "") + show(inside(value, variant->payload[i], layouts.payloadOffset(value.type, *variant, i)), depth - 1);
        }
        text += ')';
    }
    return text;
}

std::string Values::show(const DebugValue& value, int depth) {
    const Type* type = value.type;
    if (type == nullptr || (!type->is(TypeKind::Void) && !layouts.of(type))) {
        return "?";
    }
    uint8_t first = 0;
    if (sizeOf(type) > 0 && !fetch(value, &first, 1)) {
        return "(not readable)";
    }
    if (const std::optional<std::string> text = textOf(value, longestText + 1)) {
        return inQuotes(text->substr(0, longestText), text->size() > longestText);
    }
    if (type->is(TypeKind::Enum)) {
        return showEnum(value, depth);
    }
    if (isPlain(type)) {
        return showNumber(value);
    }
    if (const std::optional<Row> row = rowOf(value)) {
        return showRow(*row, depth);
    }
    switch (type->kind) {
    case TypeKind::Void: return "nothing";
    case TypeKind::Optional: {
        const std::optional<DebugValue> present = content(value);
        return present ? show(*present, depth) : "null";
    }
    case TypeKind::Result: {
        if (const std::optional<DebugValue> good = content(value)) {
            return good->type->is(TypeKind::Void) ? "success" : show(*good, depth);
        }
        return "error " + show(inside(value, type->failure, layouts.errorOffset(type)), depth);
    }
    case TypeKind::Pointer: {
        const uint64_t address = word(value);
        const std::string number = std::format("0x{:x}", address);
        const Type* target = type->element;
        if (target->is(TypeKind::Character) && target->bits == 8) {
            // Text of C ends at a zero.
            std::string text;
            char letter = 0;
            while (text.size() < 100 && control.read(address + text.size(), &letter, 1) && letter != 0) {
                text += letter;
            }
            return inQuotes(text, text.size() == 100) + " at " + number;
        }
        if (depth <= 0 || !layouts.of(target)) {
            return number;
        }
        return show({.type = target, .address = address}, depth - 1) + " at " + number;
    }
    case TypeKind::Struct: {
        const StructInfo& info = *type->structure;
        if (libraryName(type) == "Map") {
            const Row keys = rowOf(field(value, "keyList")).value();
            const Row all = rowOf(field(value, "valueList")).value();
            if (depth <= 0) {
                return keys.count == 0 ? "{}" : std::format("{{{} entries}}", keys.count);
            }
            std::string text = "{";
            for (uint64_t i = 0; i < std::min(keys.count, longestPreview); ++i) {
                text += (i > 0 ? ", " : "") + show(at(keys, i), depth - 1) + ": " + show(at(all, i), depth - 1);
            }
            return text + (keys.count > longestPreview ? std::format(", … {} entries}}", keys.count) : "}");
        }
        if (depth <= 0) {
            return "{…}";
        }
        std::string text = "{";
        for (size_t i = 0; i < std::min<size_t>(info.fields.size(), longestPreview); ++i) {
            text += (i > 0 ? ", " : "") + std::string(info.fields[i].name) + " = " + show(field(value, info.fields[i].name), depth - 1);
        }
        return text + (info.fields.size() > longestPreview ? ", …}" : "}");
    }
    case TypeKind::Function:
    case TypeKind::Capturing:
    case TypeKind::InterfacePointer: return std::format("0x{:x}", word(value));
    default: return "?";
    }
}

std::vector<DebugPart> Values::parts(const DebugValue& value) {
    std::vector<DebugPart> result;
    const Type* type = value.type;
    if (type == nullptr || !layouts.of(type) || textOf(value, 1)) {
        return result;
    }
    if (const std::optional<Row> row = rowOf(value)) {
        for (uint64_t i = 0; i < std::min(row->count, mostParts); ++i) {
            result.push_back({std::format("[{}]", i), at(*row, i)});
        }
        return result;
    }
    if (type->is(TypeKind::Struct)) {
        if (libraryName(type) == "Map") {
            const Row keys = rowOf(field(value, "keyList")).value();
            const Row all = rowOf(field(value, "valueList")).value();
            for (uint64_t i = 0; i < std::min({keys.count, all.count, mostParts}); ++i) {
                result.push_back({std::format("[{}]", show(at(keys, i), 1)), at(all, i)});
            }
            return result;
        }
        for (const Field& one : type->structure->fields) {
            result.push_back({std::string(one.name), field(value, one.name)});
        }
        return result;
    }
    if (type->is(TypeKind::Enum)) {
        const Variant* variant = variantOf(value);
        for (size_t i = 0; variant != nullptr && i < variant->payload.size(); ++i) {
            result.push_back({payloadName(type, *variant, i), inside(value, variant->payload[i], layouts.payloadOffset(type, *variant, i))});
        }
        return result;
    }
    if (const std::optional<DebugValue> behind = content(value)) {
        if (!layouts.of(behind->type)) {
            return result;
        }
        result = parts(*behind);
        if (result.empty() && type->is(TypeKind::Pointer)) {
            result.push_back({"*", *behind});
        }
        return result;
    }
    if (type->is(TypeKind::Result)) {
        return parts(inside(value, type->failure, layouts.errorOffset(type)));
    }
    return result;
}

std::optional<bool> Values::truth(const DebugValue& value) {
    uint8_t byte = 0;
    if (!value.type->is(TypeKind::Bool) || !fetch(value, &byte, 1)) {
        return std::nullopt;
    }
    return byte != 0;
}

// ---------------------------------------------------------------- computing

/// Computes an expression from the syntax tree. The debugger cannot run code of
/// the program, so there are
/// no calls except for a few that it answers itself.
class Evaluator {
public:
    Evaluator(Values& values, const SyntaxTree& tree, const FindVariable& find) : values(values), tree(tree), find(find) {}

    std::string problem;

    std::optional<DebugValue> compute(const Node* node, const Type* wanted = nullptr) {
        switch (node->kind) {
        case NodeKind::NameExpr: return variable(as<NameExpr>(node)->name.text);
        case NodeKind::SelfExpr: return variable("self");
        case NodeKind::LiteralExpr: return literal(*node, wanted);
        case NodeKind::VariantExpr: return variant(as<VariantExpr>(node)->name.text, wanted);
        case NodeKind::MemberExpr: return member(*as<MemberExpr>(node));
        case NodeKind::IndexExpr: return element(*as<IndexExpr>(node));
        case NodeKind::UnaryExpr: return unary(*as<UnaryExpr>(node), wanted);
        case NodeKind::BinaryExpr: return binary(*as<BinaryExpr>(node), wanted);
        case NodeKind::CallExpr: return call(*as<CallExpr>(node));
        default: return fail("the debugger cannot compute this");
        }
    }

    /// The bytes of a value as another type. Only for types that go together.
    std::optional<DebugValue> fitTo(DebugValue value, const Type* type) {
        if (value.type == type) {
            return value;
        }
        if (type->is(TypeKind::Optional) && !type->isNullable()) {
            std::optional<DebugValue> part = fitTo(std::move(value), type->element);
            if (!part) {
                return std::nullopt;
            }
            DebugValue result{.type = type};
            result.bytes.resize(values.sizeOf(type));
            values.fetch(*part, result.bytes.data(), values.sizeOf(type->element));
            result.bytes[values.layouts.flagOffset(type)] = 1;
            return result;
        }
        if (type->isNullable() && type->element == value.type) {
            value.type = type;
            return value;
        }
        const std::optional<Number> number = isPlain(value.type) && isPlain(type) ? numberOf(value) : std::nullopt;
        const bool isPossible = number && !value.type->is(TypeKind::Bool) && !type->is(TypeKind::Bool) && !value.type->is(TypeKind::Enum) && !type->is(TypeKind::Enum);
        if (!isPossible) {
            return fail(std::format("the value is {} and not {}", withArticle(value.type), withArticle(type)));
        }
        return make(*number, type);
    }

private:
    struct Number {
        bool isReal = false;
        llvm::APSInt integer{llvm::APInt(128, 0), false};
        double real = 0;
        double asReal() const {
            return isReal ? real : integer.isSignedIntN(64) ? static_cast<double>(integer.getSExtValue()) : integer.roundToDouble(true);
        }
    };

    Values& values;
    const SyntaxTree& tree;
    const FindVariable& find;

    std::nullopt_t fail(std::string message) {
        if (problem.empty()) {
            problem = std::move(message);
        }
        return std::nullopt;
    }

    std::optional<DebugValue> variable(std::string_view name) {
        std::optional<DebugValue> found = find(name);
        return found ? found : fail(std::format("there is no variable '{}' here", name));
    }

    static Number whole(int64_t value) {
        Number result;
        result.integer = llvm::APInt(128, static_cast<uint64_t>(value), true);
        result.integer.setIsUnsigned(false);
        return result;
    }

    std::optional<Number> numberOf(const DebugValue& value) {
        const Type* type = value.type->is(TypeKind::Enum) ? value.type->enumeration->tag : value.type;
        uint64_t raw[2] = {};
        const uint64_t size = std::min<uint64_t>(values.sizeOf(type), sizeof raw);
        if (!values.fetch(value, raw, size)) {
            return fail("the memory is not readable");
        }
        Number result;
        const llvm::APInt bits(std::max<unsigned>(type->is(TypeKind::Bool) ? 1 : type->bits, 1), llvm::ArrayRef<uint64_t>(raw, type->bits > 64 ? 2 : 1));
        if (type->is(TypeKind::Float)) {
            llvm::APFloat number(formatOf(type), bits);
            bool losesInformation = false;
            number.convert(llvm::APFloat::IEEEdouble(), llvm::APFloat::rmNearestTiesToEven, &losesInformation);
            result.isReal = true;
            result.real = number.convertToDouble();
        } else {
            result.integer = type->isSigned ? bits.sext(128) : bits.zext(128);
            result.integer.setIsUnsigned(false);
        }
        return result;
    }

    std::optional<DebugValue> make(const Number& number, const Type* type) {
        DebugValue result{.type = type};
        result.bytes.resize(values.sizeOf(type));
        if (type->is(TypeKind::Float)) {
            llvm::APFloat real(number.asReal());
            bool losesInformation = false;
            real.convert(formatOf(type), llvm::APFloat::rmNearestTiesToEven, &losesInformation);
            const llvm::APInt bits = real.bitcastToAPInt();
            std::memcpy(result.bytes.data(), bits.getRawData(), std::min<size_t>(result.bytes.size(), bits.getNumWords() * 8));
            return result;
        }
        if (number.isReal) {
            return fail(std::format("a number with a fraction is not {}", withArticle(type)));
        }
        const Type* stored = type->is(TypeKind::Enum) ? type->enumeration->tag : type;
        const unsigned bits = stored->is(TypeKind::Bool) ? 1 : stored->bits;
        const bool fits = stored->isSigned ? number.integer.isSignedIntN(bits) : bits == 128 || number.integer.isIntN(bits);
        if (!fits) {
            return fail(std::format("the number does not fit into {}", withArticle(type)));
        }
        std::memcpy(result.bytes.data(), number.integer.getRawData(), std::min<size_t>(result.bytes.size(), 16));
        return result;
    }

    DebugValue truth(bool value) { return {.type = values.program.types.boolean, .bytes = {static_cast<uint8_t>(value)}}; }

    std::string_view textOf(const Node& node) { return tree.file->text(tree.source.tokens[node.firstToken].range); }

    static std::string withoutQuotes(std::string_view text) {
        std::string result;
        text = text.substr(1, text.size() - 2);
        for (size_t i = 0; i < text.size(); ++i) {
            if (text[i] != '\\' || i + 1 == text.size()) {
                result += text[i];
                continue;
            }
            const char letter = text[++i];
            result += letter == 'n' ? '\n' : letter == 't' ? '\t' : letter == 'r' ? '\r' : letter == '0' ? '\0' : letter;
        }
        return result;
    }

    std::optional<DebugValue> literal(const Node& node, const Type* wanted) {
        const TypeTable& types = values.program.types;
        std::string text(textOf(node));
        const TokenKind kind = static_cast<const LiteralExpr&>(node).literal;
        std::erase(text, '_');
        switch (kind) {
        case TokenKind::True: return truth(true);
        case TokenKind::False: return truth(false);
        case TokenKind::Null: {
            if (wanted == nullptr || !wanted->is(TypeKind::Optional)) {
                return fail("only an optional can be null");
            }
            DebugValue result{.type = wanted};
            result.bytes.resize(values.sizeOf(wanted));
            return result;
        }
        case TokenKind::Integer: {
            llvm::APInt number;
            if (llvm::StringRef(text).getAsInteger(0, number) || number.getActiveBits() > 127) {
                return fail("the number is too large");
            }
            Number whole;
            whole.integer = number.zextOrTrunc(128);
            whole.integer.setIsUnsigned(false);
            std::optional<DebugValue> result = make(whole, whole.integer.isSignedIntN(32)   ? types.int32
                                                           : whole.integer.isSignedIntN(64) ? types.int64
                                                                                            : types.find("int128"));
            result->isLiteral = true;
            return result;
        }
        case TokenKind::Float: {
            Number number;
            number.isReal = true;
            number.real = std::strtod(text.c_str(), nullptr);
            std::optional<DebugValue> result = make(number, types.float64);
            result->isLiteral = true;
            return result;
        }
        case TokenKind::Character: {
            const std::string letters = withoutQuotes(textOf(node));
            uint32_t letter = letters.empty() ? 0 : static_cast<unsigned char>(letters[0]);
            if (letters.size() > 1) {
                letter &= letters.size() == 2 ? 0x1F : letters.size() == 3 ? 0x0F : 0x07;
                for (size_t i = 1; i < letters.size(); ++i) {
                    letter = letter << 6 | (static_cast<unsigned char>(letters[i]) & 0x3F);
                }
            }
            std::optional<DebugValue> result = make(whole(letter), types.char32);
            result->isLiteral = true;
            return result;
        }
        default: return fail("the debugger cannot compute this");
        }
    }

    std::optional<DebugValue> variant(std::string_view name, const Type* wanted) {
        while (wanted != nullptr && (wanted->is(TypeKind::Optional) || wanted->is(TypeKind::Result))) {
            wanted = wanted->is(TypeKind::Result) ? wanted->failure : wanted->element;
        }
        if (wanted == nullptr || !wanted->is(TypeKind::Enum)) {
            return fail(std::format("it is not known which enum '.{}' belongs to", name));
        }
        for (const Variant& one : wanted->enumeration->variants) {
            if (one.name == name) {
                if (!one.payload.empty()) {
                    return fail(std::format("'.{}' needs data", name));
                }
                DebugValue result{.type = wanted};
                result.bytes.resize(values.sizeOf(wanted));
                const llvm::APInt tag = one.value->extOrTrunc(128);
                std::memcpy(result.bytes.data(), tag.getRawData(), std::min<uint64_t>(values.sizeOf(wanted->enumeration->tag), 16));
                return result;
            }
        }
        return fail(std::format("'{}' has no '.{}'", toString(wanted), name));
    }

    /// Goes through pointers and optionals to what has fields.
    std::optional<DebugValue> behind(DebugValue value) {
        while (value.type->is(TypeKind::Pointer) || value.type->is(TypeKind::Optional) || value.type->is(TypeKind::Result)) {
            std::optional<DebugValue> next = values.content(value);
            if (!next) {
                return fail(value.type->is(TypeKind::Result) ? "the value is an error" : "the value is null");
            }
            value = std::move(*next);
        }
        return value;
    }

    std::optional<DebugValue> member(const MemberExpr& node) {
        const auto* name = as<NameExpr>(node.base);
        if (name != nullptr && !find(name->name.text)) {
            // A global of another module, or an enum.
            if (std::optional<DebugValue> global = find(std::format("{}.{}", name->name.text, node.name.text))) {
                return global;
            }
            for (const EnumInfo& info : values.program.enums) {
                if (info.name == name->name.text && info.type != nullptr) {
                    return variant(node.name.text, info.type);
                }
            }
        }
        std::optional<DebugValue> base = compute(node.base);
        base = base ? behind(std::move(*base)) : base;
        if (!base) {
            return std::nullopt;
        }
        if (node.name.text == "length" && !base->type->is(TypeKind::Struct)) {
            if (const std::optional<Values::Row> row = values.rowOf(*base)) {
                return make(whole(static_cast<int64_t>(row->count)), values.program.types.usize);
            }
        }
        DebugValue found = values.field(*base, node.name.text);
        return found.type != nullptr ? std::optional(std::move(found)) : fail(std::format("'{}' has no field '{}'", toString(base->type), node.name.text));
    }

    std::optional<DebugValue> element(const IndexExpr& node) {
        std::optional<DebugValue> base = compute(node.base);
        base = base ? behind(std::move(*base)) : base;
        const std::optional<DebugValue> index = base ? compute(node.index) : std::nullopt;
        if (!index) {
            return std::nullopt;
        }
        const std::optional<Values::Row> row = values.rowOf(*base);
        if (!row) {
            return fail(std::format("'{}' has no elements", toString(base->type)));
        }
        const std::optional<Number> number = isPlain(index->type) ? numberOf(*index) : std::nullopt;
        if (!number || number->isReal) {
            return fail("the position is not a whole number");
        }
        if (number->integer.isNegative() || number->integer.uge(row->count)) {
            return fail(std::format("the position is outside of the {} elements", row->count));
        }
        return values.at(*row, number->integer.getZExtValue());
    }

    std::optional<DebugValue> unary(const UnaryExpr& node, const Type* wanted) {
        std::optional<DebugValue> value = compute(node.operand, wanted);
        if (!value) {
            return std::nullopt;
        }
        switch (node.op) {
        case UnaryOperator::Unsafe: return value;
        case UnaryOperator::Dereference: {
            std::optional<DebugValue> target = value->type->is(TypeKind::Pointer) ? values.content(*value) : std::nullopt;
            return target ? target : fail("this is no pointer to a value");
        }
        case UnaryOperator::Address:
        case UnaryOperator::MutableAddress:
            if (!value->bytes.empty()) {
                return fail("this has no address");
            }
            value = make(whole(static_cast<int64_t>(value->address)), values.program.types.usize);
            value->isAddress = true;
            return value;
        case UnaryOperator::Not: {
            const std::optional<bool> isTrue = values.truth(*value);
            return isTrue ? std::optional(truth(!*isTrue)) : fail("'!' needs a bool");
        }
        case UnaryOperator::Negate:
        case UnaryOperator::Complement: {
            std::optional<Number> number = value->type->isNumber() ? numberOf(*value) : std::nullopt;
            if (!number || (number->isReal && node.op == UnaryOperator::Complement)) {
                return fail("this needs a number");
            }
            number->real = -number->real;
            if (node.op == UnaryOperator::Negate) {
                number->integer = llvm::APSInt(-number->integer, false);
            } else {
                // Only the bits of the type change.
                const unsigned bits = value->type->bits;
                const llvm::APInt part = ~number->integer.trunc(bits);
                number->integer = llvm::APSInt(value->type->isSigned ? part.sext(128) : part.zext(128), false);
            }
            std::optional<DebugValue> result = make(*number, value->type);
            if (result) {
                result->isLiteral = value->isLiteral;
            }
            return result;
        }
        default: return fail("the debugger cannot compute this");
        }
    }

    std::optional<DebugValue> binary(const BinaryExpr& node, const Type* wanted) {
        if (node.op == BinaryOperator::And || node.op == BinaryOperator::Or) {
            for (const Node* side : {node.left, node.right}) {
                const std::optional<DebugValue> value = compute(side);
                const std::optional<bool> isTrue = value ? values.truth(*value) : std::nullopt;
                if (!isTrue) {
                    return fail("'&&' and '||' need a bool on both sides");
                }
                if (*isTrue == (node.op == BinaryOperator::Or)) {
                    return truth(*isTrue);
                }
            }
            return truth(node.op == BinaryOperator::And);
        }
        const bool isEqual = node.op == BinaryOperator::Equal;
        const bool comparesEqual = isEqual || node.op == BinaryOperator::NotEqual;
        // `.Red` and null get their type from the other side.
        const auto needsType = [](const Node* side) {
            const auto* literal = as<LiteralExpr>(side);
            return side->kind == NodeKind::VariantExpr || (literal != nullptr && literal->literal == TokenKind::Null);
        };
        std::optional<DebugValue> left;
        std::optional<DebugValue> right;
        if (comparesEqual) {
            for (const auto& [text, other] : {std::pair(node.right, node.left), std::pair(node.left, node.right)}) {
                const auto* literal = as<LiteralExpr>(text);
                if (literal != nullptr && (literal->literal == TokenKind::String || literal->literal == TokenKind::RawString)) {
                    return compareText(textOf(*text), other, isEqual);
                }
            }
        }
        if (needsType(node.left)) {
            right = compute(node.right);
            left = right ? compute(node.left, right->type) : right;
        } else {
            left = compute(node.left, wanted);
            right = left ? compute(node.right, left->type) : left;
        }
        if (!left || !right) {
            return std::nullopt;
        }
        if (comparesEqual && left->type == right->type && left->type->is(TypeKind::Optional) && (needsType(node.left) || needsType(node.right))) {
            return truth((values.content(needsType(node.left) ? *right : *left).has_value() == false) == isEqual);
        }
        // What is in an optional or a result can be compared as well.
        for (std::optional<DebugValue>* side : {&left, &right}) {
            if ((*side)->type->is(TypeKind::Optional) || (*side)->type->is(TypeKind::Result)) {
                std::optional<DebugValue> present = values.content(**side);
                if (!present) {
                    return comparesEqual ? std::optional(truth(!isEqual)) : fail("the value is not there");
                }
                *side = std::move(present);
            }
        }
        if (comparesEqual && left->type->is(TypeKind::Pointer) && right->type->is(TypeKind::Pointer)) {
            return truth((values.word(*left) == values.word(*right)) == isEqual);
        }
        if (comparesEqual && left->type->is(TypeKind::Enum) && left->type == right->type) {
            return truth((values.variantOf(*left) == values.variantOf(*right)) == isEqual);
        }
        if (comparesEqual && !isPlain(left->type)) {
            const std::optional<std::string> first = values.textOf(*left, 1 << 20);
            const std::optional<std::string> second = values.textOf(*right, 1 << 20);
            if (first && second) {
                return truth((*first == *second) == isEqual);
            }
        }
        const std::optional<Number> a = isPlain(left->type) ? numberOf(*left) : std::nullopt;
        const std::optional<Number> b = a && isPlain(right->type) ? numberOf(*right) : std::nullopt;
        if (!a || !b) {
            return fail(std::format("'{}' does not go with '{}' and '{}'", spelling(node.op), toString(left->type), toString(right->type)));
        }
        const bool isReal = a->isReal || b->isReal;
        const auto compare = [&]() -> int {
            if (isReal) {
                return a->asReal() < b->asReal() ? -1 : a->asReal() > b->asReal() ? 1 : a->asReal() == b->asReal() ? 0 : 2;
            }
            return a->integer < b->integer ? -1 : a->integer > b->integer ? 1 : 0;
        };
        switch (node.op) {
        case BinaryOperator::Equal: return truth(compare() == 0);
        case BinaryOperator::NotEqual: return truth(compare() != 0);
        case BinaryOperator::Less: return truth(compare() == -1);
        case BinaryOperator::LessEqual: return truth(compare() == -1 || compare() == 0);
        case BinaryOperator::Greater: return truth(compare() == 1);
        case BinaryOperator::GreaterEqual: return truth(compare() == 1 || compare() == 0);
        default: break;
        }
        const bool leftDecides = left->isLiteral == right->isLiteral ? a->isReal || !b->isReal : !left->isLiteral;
        const Type* type = leftDecides ? left->type : right->type;
        Number result;
        if (isReal) {
            const double x = a->asReal();
            const double y = b->asReal();
            result.isReal = true;
            switch (node.op) {
            case BinaryOperator::Add: result.real = x + y; break;
            case BinaryOperator::Subtract: result.real = x - y; break;
            case BinaryOperator::Multiply: result.real = x * y; break;
            case BinaryOperator::Divide: result.real = x / y; break;
            case BinaryOperator::Remainder: result.real = std::fmod(x, y); break;
            default: return fail("this needs whole numbers");
            }
            return make(result, type->is(TypeKind::Float) ? type : values.program.types.float64);
        }
        const llvm::APInt& x = a->integer;
        const llvm::APInt& y = b->integer;
        const bool divides = node.op == BinaryOperator::Divide || node.op == BinaryOperator::Remainder;
        if (divides && y.isZero()) {
            return fail("this divides by zero");
        }
        llvm::APInt whole;
        switch (node.op) {
        case BinaryOperator::Add:
        case BinaryOperator::WrapAdd: whole = x + y; break;
        case BinaryOperator::Subtract:
        case BinaryOperator::WrapSubtract: whole = x - y; break;
        case BinaryOperator::Multiply:
        case BinaryOperator::WrapMultiply: whole = x * y; break;
        case BinaryOperator::Divide: whole = x.sdiv(y); break;
        case BinaryOperator::Remainder: whole = x.srem(y); break;
        case BinaryOperator::BitAnd: whole = x & y; break;
        case BinaryOperator::BitOr: whole = x | y; break;
        case BinaryOperator::BitXor: whole = x ^ y; break;
        case BinaryOperator::ShiftLeft: whole = x.shl(y); break;
        case BinaryOperator::ShiftRight: whole = x.ashr(y); break;
        default: return fail("the debugger cannot compute this");
        }
        const bool wraps = node.op == BinaryOperator::WrapAdd || node.op == BinaryOperator::WrapSubtract || node.op == BinaryOperator::WrapMultiply ||
                           node.op == BinaryOperator::ShiftLeft;
        if (wraps && type->bits != 0) {
            whole = type->isSigned ? whole.trunc(type->bits).sext(128) : whole.trunc(type->bits).zext(128);
        }
        result.integer = llvm::APSInt(whole, false);
        std::optional<DebugValue> made = make(result, type);
        if (made) {
            made->isLiteral = left->isLiteral && right->isLiteral;
        }
        return made;
    }

    std::optional<DebugValue> compareText(std::string_view literal, const Node* other, bool isEqual) {
        std::optional<DebugValue> value = compute(other);
        value = value ? behind(std::move(*value)) : value;
        if (!value) {
            return std::nullopt;
        }
        const std::string text = withoutQuotes(literal);
        const std::optional<std::string> found = values.textOf(*value, text.size() + 1);
        return found ? std::optional(truth((*found == text) == isEqual)) : fail("only text can be compared with text");
    }

    /// `list.count()` and the like, which the debugger answers itself.
    std::optional<DebugValue> count(const MemberExpr& callee) {
        const std::string_view name = callee.name.text;
        const bool isContent = name == "text" || name == "items";
        const bool isKnown = isContent || name == "count" || name == "length" || name == "isEmpty";
        std::optional<DebugValue> base = isKnown ? compute(callee.base) : std::nullopt;
        base = base ? behind(std::move(*base)) : base;
        const std::string_view library = base ? libraryName(base->type) : "";
        if (library.empty()) {
            return fail("the debugger cannot call functions");
        }
        const std::optional<Values::Row> row = values.rowOf(library == "Map"           ? values.field(*base, "keyList")
                                                            : library == "TextBuilder" ? values.field(*base, "letters")
                                                                                       : *base);
        if (!row) {
            return fail("the debugger cannot call functions");
        }
        if (isContent) {
            return base; // It looks the same.
        }
        return name == "isEmpty" ? std::optional(truth(row->count == 0)) : make(whole(static_cast<int64_t>(row->count)), values.program.types.usize);
    }

    /// `cast<int32>(x)`
    std::optional<DebugValue> call(const CallExpr& node) {
        if (const auto* method = as<MemberExpr>(node.callee); method != nullptr && node.arguments.empty()) {
            return count(*method);
        }
        const auto* name = as<NameExpr>(node.callee);
        const auto* wanted = name != nullptr && name->name.text == "cast" && name->arguments.size() == 1 ? as<NamedType>(name->arguments[0]) : nullptr;
        const Type* type = wanted != nullptr && wanted->path.size() == 1 ? values.program.types.find(wanted->path[0].text) : nullptr;
        if (type == nullptr || !isPlain(type) || node.arguments.size() != 1) {
            return fail("the debugger cannot call functions");
        }
        const std::optional<DebugValue> value = compute(node.arguments[0]);
        std::optional<Number> number = value && isPlain(value->type) ? numberOf(*value) : std::nullopt;
        if (!number) {
            return fail("only numbers can be converted");
        }
        if (number->isReal && !type->is(TypeKind::Float)) {
            number = whole(static_cast<int64_t>(number->real));
        }
        return make(*number, type);
    }
};

namespace {

/// Calls `use` with the tree of an expression.
template <typename Use>
void withExpression(const std::string& text, std::string& problem, const Use& use) {
    const SourceFile file("expression", "val x = " + text + ";");
    Diagnostics diagnostics;
    SyntaxTree tree;
    parse(file, diagnostics, tree, ParseMode::Statements);
    const auto* statement = tree.items.size() == 1 ? as<LocalStmt>(tree.items[0]) : nullptr;
    if (diagnostics.hasErrors() || statement == nullptr || statement->value == nullptr) {
        problem = "this is no expression";
        return;
    }
    use(tree, statement->value);
}

} // namespace

std::optional<DebugValue> Values::evaluate(const std::string& text, const FindVariable& find, std::string& problem) {
    std::optional<DebugValue> result;
    withExpression(text, problem, [&](const SyntaxTree& tree, const Node* node) {
        Evaluator evaluator(*this, tree, find);
        result = evaluator.compute(node);
        problem = std::move(evaluator.problem);
    });
    return result;
}

bool Values::assign(const DebugValue& target, const std::string& text, const FindVariable& find, std::string& problem) {
    if (!target.bytes.empty() || target.address == 0) {
        problem = "this value has no place in memory of its own";
        return false;
    }
    const Type* type = target.type;
    if (type->is(TypeKind::Struct) || type->is(TypeKind::Array) || type->is(TypeKind::Result) || (type->is(TypeKind::Enum) && type->enumeration->hasPayload)) {
        problem = "only its parts can be changed";
        return false;
    }
    std::optional<DebugValue> value;
    withExpression(text, problem, [&](const SyntaxTree& tree, const Node* node) {
        Evaluator evaluator(*this, tree, find);
        value = evaluator.compute(node, type);
        value = value ? evaluator.fitTo(std::move(*value), type) : value;
        problem = std::move(evaluator.problem);
    });
    if (!value) {
        return false;
    }
    std::vector<uint8_t> bytes(sizeOf(type));
    if (!fetch(*value, bytes.data(), bytes.size()) || !control.write(target.address, bytes.data(), bytes.size())) {
        problem = "the memory cannot be changed";
        return false;
    }
    return true;
}

} // namespace crucio
