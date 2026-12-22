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

/// Puts another value in a place, and returns the one that was there. This is
/// how a resource gets out of a field or an array.
pub T replace<T>(*var T place, @escapes T value) {
    unsafe {
        val old = *place;
        *place = value;
        return old;
    }
}

pub enum Os { Linux, MacOs, Windows }
pub enum Arch { X64, Arm64 }
pub enum BuildMode { Debug, ReleaseSafe, ReleaseFast }

/// What the program is built for.
pub struct Target {
    pub Os os;
    pub Arch arch;
    pub BuildMode mode;
}

pub enum TypeKind {
    Bool, Integer, Float, Character, Struct, Enum, Pointer, Slice, Array, Optional, Function, Interface, Other,
}

/// What 'typeInfo<T>()' gives.
pub struct TypeInfo {
    pub TypeKind kind;
    pub string name;
    pub usize size;
    pub usize alignment;
    pub []FieldInfo fields; // Of a struct.
    pub []VariantInfo variants; // Of an enum.
}

/// A field of a struct. In a 'comptime for', 'field.Type' is its type, and
/// 'field.of(pointer)' turns a pointer to the struct into one to the field.
pub struct FieldInfo {
    pub string name;
    pub string typeName;
    pub usize offset;
    pub bool isPublic;
    usize owner; // A number of the compiler for the struct.
    usize index;
}

pub struct VariantInfo {
    pub string name;
    pub int128 number;
    pub usize dataCount; // How many values come with it.
}
)crucio";

} // namespace crucio
