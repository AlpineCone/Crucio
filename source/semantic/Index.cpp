#include "semantic/Index.h"

namespace crucio {

const Definition* Index::define(Definition definition) {
    const auto [found, isNew] = known.try_emplace({definition.module, definition.range.begin, definition.name}, nullptr);
    if (isNew) {
        found->second = &definitions.emplace_back(std::move(definition));
    }
    return found->second;
}

void Index::use(const Module* module, SourceRange range, const Definition* definition) {
    // Generic code is checked for all arguments first, and that is what a reader wants to see.
    uses[module].try_emplace(range.begin, NameUse{range, definition});
}

const NameUse* Index::find(const Module* module, uint32_t offset) const {
    const auto names = uses.find(module);
    if (names == uses.end()) {
        return nullptr;
    }
    auto next = names->second.upper_bound(offset);
    if (next == names->second.begin()) {
        return nullptr;
    }
    const NameUse& before = std::prev(next)->second;
    return offset <= before.range.end ? &before : nullptr;
}

} // namespace crucio
