#include "semantic/Registers.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <format>
#include <optional>

namespace crucio {

namespace {

struct Known {
    enum class Kind : uint8_t { General, Vector, Other };
    Kind kind = Kind::General;
    unsigned number = 0;
    unsigned bits = 64; ///< As large as the name says.
};

/// The number at the end of `name` after `start`, if there is nothing else.
std::optional<unsigned> numberAfter(std::string_view name, std::string_view start, unsigned limit) {
    if (!name.starts_with(start) || name.size() == start.size() || (name[start.size()] == '0' && name.size() > start.size() + 1)) {
        return std::nullopt;
    }
    unsigned number = 0;
    const char* const end = name.data() + name.size();
    const auto [stop, failure] = std::from_chars(name.data() + start.size(), end, number);
    return failure == std::errc() && stop == end && number < limit ? std::optional(number) : std::nullopt;
}

// In the order of their numbers, for 64, 32, 16 and 8 bits.
constexpr std::array<std::array<std::string_view, 8>, 4> oldNames{{
    {"rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi"},
    {"eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi"},
    {"ax", "cx", "dx", "bx", "sp", "bp", "si", "di"},
    {"al", "cl", "dl", "bl", "spl", "bpl", "sil", "dil"},
}};

std::optional<Known> findX86(std::string_view name) {
    for (unsigned size = 0; size < 4; ++size) {
        const auto found = std::ranges::find(oldNames[size], name);
        if (found != oldNames[size].end()) {
            return Known{Known::Kind::General, static_cast<unsigned>(found - oldNames[size].begin()), 64u >> size};
        }
        // r8, r8d, r8w and r8b.
        constexpr std::string_view endings = " dwb";
        std::string_view stem = name;
        if (size != 0 && name.ends_with(endings[size])) {
            stem.remove_suffix(1);
        } else if (size != 0) {
            continue;
        }
        if (const auto number = numberAfter(stem, "r", 16); number && *number >= 8) {
            return Known{Known::Kind::General, *number, 64u >> size};
        }
    }
    if (const auto number = numberAfter(name, "xmm", 16)) {
        return Known{Known::Kind::Vector, *number, 128};
    }
    for (const std::string_view start : {"ymm", "zmm", "mm", "k", "st"}) {
        if (numberAfter(name, start, start.size() == 3 ? 32 : 8)) {
            return Known{Known::Kind::Other};
        }
    }
    return std::nullopt;
}

std::optional<Known> findArm(std::string_view name) {
    constexpr std::array<std::pair<std::string_view, unsigned>, 8> starts{{
        {"x", 64}, {"w", 32}, {"v", 128}, {"q", 128}, {"d", 64}, {"s", 32}, {"h", 16}, {"b", 8}}};
    for (const auto& [start, bits] : starts) {
        const bool isGeneral = start == "x" || start == "w";
        if (const auto number = numberAfter(name, start, isGeneral ? 31 : 32)) {
            return Known{isGeneral ? Known::Kind::General : Known::Kind::Vector, *number, bits};
        }
    }
    if (name == "sp") {
        return Known{Known::Kind::General, 31, 64};
    }
    return std::nullopt;
}

std::string nameOf(const Known& known, uint64_t bits, bool isArm) {
    if (known.kind == Known::Kind::Vector) {
        return std::format("{}{}", isArm ? "v" : "xmm", known.number);
    }
    if (isArm) {
        return std::format("{}{}", bits > 32 ? "x" : "w", known.number);
    }
    const unsigned size = bits > 32 ? 0 : bits > 16 ? 1 : bits > 8 ? 2 : 3;
    return known.number < 8 ? std::string(oldNames[size][known.number])
                            : std::format("r{}{}", known.number, std::array{"", "d", "w", "b"}[size]);
}

/// Whether the code around the assembly cannot do without a register.
bool isReserved(const Known& known, bool isArm) {
    if (known.kind != Known::Kind::General) {
        return false;
    }
    // The stack, the frame, and on ARM also the one that belongs to the system.
    return isArm ? known.number == 18 || known.number == 29 || known.number == 31 : known.number == 4 || known.number == 5;
}

uint64_t bitsOf(const Type* type) {
    if (type->is(TypeKind::Vector)) {
        return type->length * type->element->bits;
    }
    return type->bits != 0 ? type->bits : 64; // An address.
}

} // namespace

bool fitsRegister(const Type* type) {
    if (type->is(TypeKind::Vector)) {
        // Larger ones need processors that not everyone has.
        return type->element->isNumber() && (bitsOf(type) == 64 || bitsOf(type) == 128);
    }
    return type->is(TypeKind::Pointer) || type->isNullable() || type->is(TypeKind::Function) ||
           ((type->isNumber() || type->is(TypeKind::Character)) && type->bits <= 64);
}

Register findRegister(std::string_view name, const Type* type, bool isArm) {
    const std::optional<Known> known = isArm ? findArm(name) : findX86(name);
    if (!known) {
        return {.name = {}, .family = {}, .problem = std::format("this processor has no register '{}' for values", name)};
    }
    Register result{nameOf(*known, bitsOf(type), isArm), nameOf(*known, 64, isArm)};
    const bool wantsVector = type->is(TypeKind::Vector) || type->is(TypeKind::Float);
    if (isReserved(*known, isArm)) {
        result.problem = std::format("the compiler needs the register '{}' itself", name);
    } else if (known->kind == Known::Kind::Other || wantsVector != (known->kind == Known::Kind::Vector) || bitsOf(type) > known->bits) {
        result.problem = std::format("the register '{}' cannot hold '{}'", name, toString(type));
    }
    return result;
}

Register findChanged(std::string_view name, bool isArm) {
    const std::optional<Known> known = isArm ? findArm(name) : findX86(name);
    if (!known) {
        return {.name = {}, .family = {}, .problem = std::format("this processor has no register '{}'", name)};
    }
    if (known->kind == Known::Kind::Other) {
        return {std::string(name), std::string(name)};
    }
    Register result{nameOf(*known, 64, isArm), nameOf(*known, 64, isArm)};
    if (isReserved(*known, isArm)) {
        result.problem = std::format("the compiler needs the register '{}' itself, so the code must leave it as it was", name);
    }
    return result;
}

} // namespace crucio
