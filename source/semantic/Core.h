#pragma once

namespace crucio {

/// The declarations that every module can use without an import.
inline constexpr const char* coreSource = R"crucio(
/// Values that may be copied. All types have this except resources.
pub interface Copyable {}

/// Values that '==' works on. All types have this whose parts have it.
pub interface Equatable {}

/// Values with an order. Numbers and characters have this.
pub interface Ordered : Copyable {
    bool lessThan(*self, *Self other);
}
)crucio";

} // namespace crucio
