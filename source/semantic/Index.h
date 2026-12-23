#pragma once

#include "semantic/Ir.h"
#include "semantic/Module.h"

#include <deque>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace crucio {

// What the checker finds out about the names in a program, for editors.

enum class NameKind : uint8_t {
    Module, Type, TypeParameter, ValueParameter, Function, Method, Global, Field, Variant, Parameter, Local, Builtin,
};

/// Something that has a name.
struct Definition {
    NameKind kind = NameKind::Local;
    std::string name;
    const Module* module = nullptr; ///< Where it is. Null if the compiler brings it along.
    SourceRange range{};            ///< Its name there. Empty in a C header.
    const Type* type = nullptr;     ///< Of a value, or the type itself. May be null.
    const Module* target = nullptr; ///< What an import leads to.
    const Function* function = nullptr;
    bool isMutable = false;
    List<GenericParameter> generics{}; ///< Of a type with parameters.
};

/// A place where a name is written.
struct NameUse {
    SourceRange range;
    const Definition* definition = nullptr;
};

/// What an editor may suggest at one place.
struct Suggestions {
    enum class Place : uint8_t {
        Nowhere, ///< The checker did not get there.
        Value,   ///< Anything that has a name here, and most keywords.
        Type,
        Member,  ///< Something after a dot.
        Field,   ///< A field in the literal of a struct.
    };
    const Module* module = nullptr;
    uint32_t offset = 0; ///< Of the name that is being written.
    Place place = Place::Nowhere;
    const Type* wanted = nullptr; ///< What would fit best. May be null.
    std::vector<Definition> items;
    const Module* header = nullptr; ///< A C header whose names all fit.
};

struct Index {
    std::deque<Definition> definitions;
    std::map<const Module*, std::map<uint32_t, NameUse>> uses; ///< By where they begin.
    /// Methods, and what they implement in an interface.
    std::vector<std::pair<const Definition*, const Definition*>> related;
    Suggestions suggestions;
    /// The cases that a 'switch' lacks and the fields that a value lacks, as they
    /// can be written, by where the error is.
    std::map<std::pair<const Module*, uint32_t>, std::vector<std::string>> missing;

    /// The one entry for what has its name at this place.
    const Definition* define(Definition definition);
    void use(const Module* module, SourceRange range, const Definition* definition);
    /// The name at a place, or right before it. Null if there is none.
    const NameUse* find(const Module* module, uint32_t offset) const;

private:
    std::map<std::tuple<const Module*, uint32_t, std::string>, const Definition*> known;
};

} // namespace crucio
