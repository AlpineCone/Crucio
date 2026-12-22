#pragma once

#include <memory_resource>
#include <new>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

namespace crucio {

/// Owns the syntax tree of one file. Everything in it is freed at once, so it
/// holds only types that need no destructor.
class Arena {
public:
    template <typename T, typename... Args>
    T* create(Args&&... args) {
        static_assert(std::is_trivially_destructible_v<T>);
        return new (memory.allocate(sizeof(T), alignof(T))) T(std::forward<Args>(args)...);
    }

    template <typename T>
    std::span<T> copy(const std::vector<T>& items) {
        static_assert(std::is_trivially_copyable_v<T>);
        if (items.empty()) {
            return {};
        }
        T* data = static_cast<T*>(memory.allocate(items.size() * sizeof(T), alignof(T)));
        std::uninitialized_copy(items.begin(), items.end(), data);
        return {data, items.size()};
    }

private:
    std::pmr::monotonic_buffer_resource memory;
};

} // namespace crucio
