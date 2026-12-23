#include "comptime/Interpreter.h"

#include "semantic/Module.h"

#include <llvm/ADT/ScopeExit.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <format>
#include <map>
#include <memory>
#include <optional>
#include <unordered_map>
#include <variant>

#ifdef _MSC_VER
#include <intrin.h>
#endif

namespace crucio {

namespace {

using llvm::APFloat;
using llvm::APInt;
using llvm::APSInt;

/// Work that a program may do before it is taken for one that never ends.
#if defined(__SANITIZE_ADDRESS__) || (defined(__has_feature) && __has_feature(address_sanitizer))
constexpr uint64_t defaultStepLimit = 5'000'000; // The sanitizer makes this code much slower.
#else
constexpr uint64_t defaultStepLimit = 100'000'000;
#endif

struct Object;
struct Value;

/// A pointer: a value inside of an object. Keeps the object, so a pointer to a
/// variable that is gone can be told apart.
struct Reference {
    std::shared_ptr<Object> object;
    Value* place = nullptr;
};
struct SliceValue {
    Reference first; ///< The elements after it follow in memory.
    uint64_t length = 0;
};
struct InterfaceValue {
    Reference self;
    const MethodTable* table = nullptr;
};

/// An inline function and the variables that it captured.
struct CapturingValue {
    const Function* function = nullptr;
    std::vector<std::shared_ptr<Object>> captures;
};

/// A value of the program. Structs, arrays, and enums with data have `Parts`.
/// So have optionals and results, with one part or none. An absent pointer has
/// no data.
struct Value {
    using Parts = std::vector<Value>;
    std::variant<std::monostate, APSInt, APFloat, Reference, SliceValue, InterfaceValue, const Function*, CapturingValue, const Type*, Parts> data;
    /// The variant of an enum with data. For an optional, 1 if it has a value.
    /// For a result, 1 if it has an error.
    uint32_t index = 0;

    const APSInt& number() const { return std::get<APSInt>(data); }
    const APFloat& real() const { return std::get<APFloat>(data); }
    Parts& parts() { return std::get<Parts>(data); }
    const Parts& parts() const { return std::get<Parts>(data); }
    const Reference& reference() const { return std::get<Reference>(data); }
    const SliceValue& slice() const { return std::get<SliceValue>(data); }
    bool isTrue() const { return !number().isZero(); }
};

/// A variable, a global or a temporary value.
struct Object {
    Value value;
    bool isAlive = true;
    bool isAllocated = false; ///< Whether it is on the heap.
    bool isLasting = false; ///< Whether it belongs to a value that the program keeps.
    const Global* global = nullptr;
    /// Parts that were replaced as a whole. Pointers may still lead there.
    std::vector<Value::Parts> retired;
};

const Type* withoutEnum(const Type* type) {
    return type->is(TypeKind::Enum) && !type->enumeration->hasPayload ? type->enumeration->tag : type;
}

const llvm::fltSemantics& semantics(const Type* type) {
    switch (type->bits) {
    case 16: return APFloat::IEEEhalf();
    case 32: return APFloat::IEEEsingle();
    case 64: return APFloat::IEEEdouble();
    default: return APFloat::IEEEquad();
    }
}

class Interpreter {
public:
    Interpreter(Program& program, const PrepareFunction& prepare)
        : program(program), prepare(prepare) {}

    Evaluation evaluate(const Expr& expr) {
        Frame outside;
        frame = &outside;
        const Value value = eval(&expr);
        if (isRunning()) {
            result.value = toExpr(value, expr.type, expr.range);
        }
        return std::move(result);
    }

    Evaluation execute(const Function& block) {
        call(block, {});
        return std::move(result);
    }

private:
    Program& program;
    const PrepareFunction& prepare;
    Evaluation result;
    uint64_t steps = 0;
    uint64_t stepLimit = defaultStepLimit;

    /// What the code is doing. Everything but `Next` skips the code up to the
    /// place that handles it.
    enum class Flow : uint8_t { Next, Break, Continue, Return, Stop };
    Flow flow = Flow::Next;

    struct Frame {
        const Function* function = nullptr;
        Frame* caller = nullptr;
        SourceRange callRange;
        std::unordered_map<const Local*, std::shared_ptr<Object>> locals;
        std::vector<const Local*> temporaries; ///< Those that end with the blocks around here.
        const Stmt* target = nullptr; ///< The loop that `break` or `continue` belongs to.
        Value returned;
        bool isFailing = false; ///< Whether `returned` is an error.
    };
    Frame* frame = nullptr;
    std::unordered_map<const Global*, std::shared_ptr<Object>> globals;
    std::unordered_map<const Expr*, std::shared_ptr<Object>> texts;

    bool isRunning() const { return flow == Flow::Next; }

    // ------------------------------------------------------------ failures

    void stop(Evaluation::Status status) {
        if (flow != Flow::Stop) {
            result.status = status;
            flow = Flow::Stop;
        }
    }
    void fail(SourceRange range, std::string problem) {
        if (flow == Flow::Stop) {
            return;
        }
        stop(Evaluation::Status::Failed);
        result.problem = std::move(problem);
        int shown = 0;
        for (const Frame* at = frame; at != nullptr && at->function != nullptr; at = at->caller) {
            const SourceFile& file = *at->function->file;
            const LineColumn place = file.lineColumn(range.begin);
            if (++shown <= 8) {
                result.trace += std::format("{}{}:{}:{} in '{}'", shown == 1 ? "at " : ", called at ", file.path(),
                                            place.line, place.column, at->function->name);
            }
            range = at->callRange;
        }
        if (shown > 8) {
            result.trace += ", and so on";
        }
    }
    bool require(bool good, SourceRange range, std::string_view problem) {
        if (!good) {
            fail(range, std::string(problem));
        }
        return good;
    }
    /// Counts work. Returns false if the code must not go on.
    bool step(SourceRange range, uint64_t count = 1) {
        steps += count;
        if (steps > stepLimit) {
            fail(range, "it takes too many steps");
        } else if (program.stackStart - stackAddress() > program.stackSize) {
            fail(range, "the calls are nested too deeply");
        }
        return isRunning();
    }

    // ------------------------------------------------------------ values

    static Value integer(APSInt number) { return {.data = std::move(number)}; }
    static Value boolean(bool value) { return integer(APSInt(APInt(1, value), true)); }
    static Value unsignedNumber(uint64_t value, unsigned bits = 64) { return integer(APSInt(APInt(bits, value), true)); }
    static Value whole(Value::Parts parts, uint32_t index = 0) { return {.data = std::move(parts), .index = index}; }

    static std::shared_ptr<Object> makeObject(Value value) {
        auto object = std::make_shared<Object>();
        object->value = std::move(value);
        return object;
    }
    static Reference pointerTo(const std::shared_ptr<Object>& object) { return {object, &object->value}; }

    /// The value whose bytes are all zero. Structs from C may leave out fields.
    Value zero(const Type* type, SourceRange range) {
        switch (type->kind) {
        case TypeKind::Bool: return boolean(false);
        case TypeKind::Integer:
        case TypeKind::Character: return integer(APSInt(APInt(type->bits, 0), !type->isSigned));
        case TypeKind::Float: return {.data = APFloat(semantics(type), 0)};
        case TypeKind::Enum:
            if (!type->enumeration->hasPayload) {
                return zero(type->enumeration->tag, range);
            }
            return {};
        case TypeKind::Optional: return type->isNullable() ? Value{} : whole({});
        case TypeKind::Vector:
        case TypeKind::Array: {
            if (!step(range, type->length)) {
                return {};
            }
            return whole(Value::Parts(static_cast<size_t>(type->length), zero(type->element, range)));
        }
        case TypeKind::Struct: {
            Value::Parts parts;
            for (const Field& field : type->structure->fields) {
                parts.push_back(zero(field.type, range));
            }
            return whole(std::move(parts));
        }
        default: return {};
        }
    }

    /// Replaces a value. Parts stay where they are, because pointers may lead
    /// to them.
    static void replace(Object& object, Value& place, Value value) {
        auto* parts = std::get_if<Value::Parts>(&place.data);
        if (parts == nullptr) {
            place = std::move(value);
            return;
        }
        auto* newParts = std::get_if<Value::Parts>(&value.data);
        if (newParts != nullptr && parts->size() == newParts->size() && place.index == value.index) {
            for (size_t i = 0; i < parts->size(); ++i) {
                replace(object, (*parts)[i], std::move((*newParts)[i]));
            }
            return;
        }
        object.retired.push_back(std::move(*parts));
        place = std::move(value);
    }

    /// Follows a pointer. Returns null after a failure.
    Value* follow(const Reference& reference, SourceRange range) {
        if (reference.place == nullptr || !reference.object->isAlive) {
            fail(range, "the pointer leads to a variable that is gone");
            return nullptr;
        }
        return reference.place;
    }

    // ------------------------------------------------------------ places

    std::shared_ptr<Object> objectOf(const Global& global, SourceRange range) {
        if (global.isMutable || global.isExtern) {
            fail(range, std::format("'{}' {}", global.name,
                                    global.isExtern ? "belongs to C" : "can change while the program runs"));
            return nullptr;
        }
        auto& object = globals[&global];
        if (object == nullptr) {
            object = makeObject({});
            object->global = &global;
            Value value = eval(global.value);
            object->value = std::move(value);
        }
        return object;
    }

    /// The place of an expression, or of a new object that holds its value.
    Reference place(const Expr* expr) {
        if (!step(expr->range)) {
            return {};
        }
        switch (expr->kind) {
        case ExprKind::Local: {
            const auto found = frame->locals.find(expr->local);
            if (found == frame->locals.end()) {
                fail(expr->range, std::format("'{}' is known only when the program runs", expr->local->name));
                return {};
            }
            if (!found->second->isAlive) {
                fail(expr->range, std::format("'{}' is gone", expr->local->name));
                return {};
            }
            return pointerTo(found->second);
        }
        case ExprKind::Temporary: {
            Value value = eval(expr->a);
            if (!isRunning()) {
                return {};
            }
            declare(expr->local, std::move(value));
            frame->temporaries.push_back(expr->local);
            frame->locals[expr->local]->isLasting = frame->function == nullptr;
            return pointerTo(frame->locals[expr->local]);
        }
        case ExprKind::Global: {
            const auto object = objectOf(*expr->global, expr->range);
            return object != nullptr ? pointerTo(object) : Reference{};
        }
        case ExprKind::Dereference: {
            const Value pointer = eval(expr->a);
            return isRunning() && follow(pointer.reference(), expr->range) != nullptr ? pointer.reference() : Reference{};
        }
        case ExprKind::Field: {
            Reference base = place(expr->a);
            if (!isRunning()) {
                return {};
            }
            const Type* type = expr->a->type;
            if (type->is(TypeKind::Struct) && type->structure->fields[expr->index].isShared) {
                fail(expr->range, "fields that share their memory cannot be used while compiling");
                return {};
            }
            return {std::move(base.object), &base.place->parts()[expr->index]};
        }
        case ExprKind::Element: {
            Reference base = place(expr->a);
            const std::optional<uint64_t> index = isRunning() ? position(expr->b, expr->a->type->length) : std::nullopt;
            if (!index.has_value()) {
                return {};
            }
            return {std::move(base.object), &base.place->parts()[*index]};
        }
        case ExprKind::SliceElement: {
            const Value slice = eval(expr->a);
            const std::optional<uint64_t> index = isRunning() ? position(expr->b, slice.slice().length) : std::nullopt;
            if (!index.has_value() || follow(slice.slice().first, expr->range) == nullptr) {
                return {};
            }
            return {slice.slice().first.object, slice.slice().first.place + *index};
        }
        case ExprKind::Convert:
            if (expr->conversion == Conversion::Unwrap && !expr->a->type->isNullable()) {
                Reference base = place(expr->a);
                return isRunning() ? Reference{std::move(base.object), base.place->parts().data()} : Reference{};
            }
            break;
        default: break;
        }
        Value value = eval(expr);
        return isRunning() ? pointerTo(makeObject(std::move(value))) : Reference{};
    }

    /// The value of an index that must be less than `length`.
    std::optional<uint64_t> position(const Expr* index, uint64_t length) {
        const Value value = eval(index);
        if (!isRunning()) {
            return std::nullopt;
        }
        const APSInt& number = value.number();
        if (number.isNegative() || number.getActiveBits() > 64 || number.getZExtValue() >= length) {
            fail(index->range, "index out of bounds");
            return std::nullopt;
        }
        return number.getZExtValue();
    }

    // ------------------------------------------------------------ expressions

    Value eval(const Expr* expr) {
        if (expr == nullptr || !step(expr->range)) {
            stop(Evaluation::Status::Broken);
            return {};
        }
        const Type* type = expr->type;
        switch (expr->kind) {
        case ExprKind::Error: stop(Evaluation::Status::Broken); return {};
        case ExprKind::Unknown: stop(Evaluation::Status::Unknown); return {};
        case ExprKind::Integer: return integer(*expr->integer);
        case ExprKind::Float: return {.data = *expr->real};
        case ExprKind::Null: return type->isNullable() ? Value{} : whole({});
        case ExprKind::String: return textValue(expr);
        case ExprKind::Type: return {.data = expr->made};
        case ExprKind::Function: return {.data = const_cast<const Function*>(expr->function)};
        case ExprKind::Capture: {
            CapturingValue made;
            made.function = expr->function;
            for (const Local* each : expr->function->captures) {
                const auto found = frame->locals.find(each);
                if (found == frame->locals.end()) {
                    fail(expr->range, std::format("'{}' is known only when the program runs", each->name));
                    return {};
                }
                made.captures.push_back(found->second);
            }
            return {.data = std::move(made)};
        }
        case ExprKind::Local:
        case ExprKind::Global:
        case ExprKind::Dereference:
        case ExprKind::Field:
        case ExprKind::Element:
        case ExprKind::SliceElement:
        case ExprKind::Temporary: {
            const Reference from = place(expr);
            return isRunning() ? read(*from.place, expr->range) : Value{};
        }
        case ExprKind::Address: {
            Reference pointer = place(expr->a);
            return isRunning() ? Value{.data = std::move(pointer)} : Value{};
        }
        case ExprKind::ArraySlice: {
            Reference array = place(expr->a);
            if (!isRunning()) {
                return {};
            }
            return {.data = SliceValue{{std::move(array.object), array.place->parts().data()}, expr->a->type->length}};
        }
        case ExprKind::SliceOf: return sliceOf(expr);
        case ExprKind::Length: {
            const Value slice = eval(expr->a);
            return isRunning() ? unsignedNumber(slice.slice().length) : Value{};
        }
        case ExprKind::Data: {
            const Value slice = eval(expr->a);
            return isRunning() ? Value{.data = slice.slice().first} : Value{};
        }
        case ExprKind::MakeSlice: return makeSlice(expr);
        case ExprKind::VolatileRead:
        case ExprKind::VolatileWrite: fail(expr->range, "hardware cannot be reached while compiling"); return {};
        case ExprKind::Uninitialized: return garbage(type);
        case ExprKind::Offset: fail(expr->range, "pointers cannot be moved while compiling"); return {};
        case ExprKind::Unary: return unary(expr);
        case ExprKind::Binary: {
            const Value left = eval(expr->a);
            const Value right = isRunning() ? eval(expr->b) : Value{};
            return isRunning() ? binary(expr->binary, expr->a->type, left, expr->b->type, right, expr->range) : Value{};
        }
        case ExprKind::And: {
            Value left = eval(expr->a);
            return isRunning() && left.isTrue() ? eval(expr->b) : left;
        }
        case ExprKind::Or: {
            Value left = eval(expr->a);
            return isRunning() && !left.isTrue() ? eval(expr->b) : left;
        }
        case ExprKind::Convert: return convert(expr);
        case ExprKind::Call: return callValue(expr);
        case ExprKind::Struct: {
            Value::Parts parts(expr->items.size());
            std::vector<size_t> order;
            for (size_t i = 0; i < parts.size(); ++i) {
                if (expr->items[i] != nullptr) {
                    order.push_back(i);
                } else {
                    parts[i] = zero(type->structure->fields[i].type, expr->range);
                }
            }
            std::ranges::stable_sort(order, {}, [&](size_t i) { return expr->items[i]->range.begin; });
            for (const size_t i : order) {
                parts[i] = eval(expr->items[i]);
                if (!isRunning() || !checkBits(type->structure->fields[i], parts[i], expr->items[i]->range)) {
                    return {};
                }
            }
            return whole(std::move(parts));
        }
        case ExprKind::Array: return items(expr, 0);
        case ExprKind::Fill: {
            const Value value = eval(expr->a);
            return isRunning() && step(expr->range, type->length)
                       ? whole(Value::Parts(static_cast<size_t>(type->length), value))
                       : Value{};
        }
        case ExprKind::Variant:
            return type->enumeration->hasPayload
                       ? items(expr, static_cast<uint32_t>(expr->index))
                       : integer(*type->enumeration->variants[expr->index].value);
        case ExprKind::Coalesce: {
            Value left = eval(expr->a);
            if (!isRunning()) {
                return {};
            }
            if (!isPresent(left, expr->a->type)) {
                return eval(expr->b);
            }
            return type == expr->a->type || expr->a->type->isNullable() ? left : std::move(left.parts()[0]);
        }
        case ExprKind::If: {
            const Value condition = eval(expr->a);
            return isRunning() ? eval(condition.isTrue() ? expr->b : expr->c) : Value{};
        }
        case ExprKind::Jump: run(expr->jump); return {};
        case ExprKind::Never: eval(expr->a); return {};
        case ExprKind::Switch: return pick(expr);
        case ExprKind::Try: {
            Value attempted = eval(expr->a);
            if (!isRunning()) {
                return {};
            }
            if (attempted.index == 1) {
                leaveWithError(expr->a->type->failure, std::move(attempted.parts()[0]));
                return {};
            }
            return std::move(attempted.parts()[0]);
        }
        case ExprKind::Catch: {
            Value attempted = eval(expr->a);
            if (!isRunning()) {
                return {};
            }
            if (attempted.index == 0) {
                return std::move(attempted.parts()[0]);
            }
            declare(expr->local, std::move(attempted.parts()[0]));
            const llvm::scope_exit ending([&] { endLife(expr->local); });
            if (expr->body != nullptr) {
                run(expr->body);
                return {};
            }
            return eval(expr->b);
        }
        case ExprKind::CallMethod: break; // Handled by the call around it.
        }
        fail(expr->range, "this cannot be done while compiling");
        return {};
    }

    /// Copies a value out of its place. Large ones count as more work.
    Value read(const Value& value, SourceRange range) {
        const auto* parts = std::get_if<Value::Parts>(&value.data);
        return parts == nullptr || step(range, parts->size()) ? value : Value{};
    }

    Value items(const Expr* expr, uint32_t index) {
        Value::Parts parts;
        parts.reserve(expr->items.size());
        for (const Expr* item : expr->items) {
            parts.push_back(eval(item));
            if (!isRunning()) {
                return {};
            }
        }
        return whole(std::move(parts), index);
    }

    static bool isPresent(const Value& value, const Type* type) {
        return type->isNullable() ? !std::holds_alternative<std::monostate>(value.data) : value.index == 1;
    }

    Value textValue(const Expr* expr) {
        auto& object = texts[expr];
        if (object == nullptr) {
            if (!step(expr->range, expr->text.size())) {
                return {};
            }
            Value::Parts parts;
            parts.reserve(expr->text.size());
            for (const char byte : expr->text) {
                parts.push_back(unsignedNumber(static_cast<unsigned char>(byte), 8));
            }
            object = makeObject(whole(std::move(parts)));
        }
        Reference first{object, object->value.parts().data()};
        if (expr->type->is(TypeKind::Slice)) {
            return {.data = SliceValue{std::move(first), expr->text.size()}};
        }
        return {.data = std::move(first)};
    }

    /// Constants write slices as the address of an element and a length. Any
    /// other pointer is from unsafe code.
    Value makeSlice(const Expr* expr) {
        if (expr->b->kind == ExprKind::Integer && expr->b->integer->isZero()) {
            return {.data = SliceValue{}};
        }
        const Expr* element = expr->a->kind == ExprKind::Address ? expr->a->a : nullptr;
        if (element == nullptr || element->kind != ExprKind::Element || element->b->kind != ExprKind::Integer ||
            expr->b->kind != ExprKind::Integer) {
            fail(expr->range, "pointers cannot be made into slices while compiling");
            return {};
        }
        Reference array = place(element->a);
        if (!isRunning()) {
            return {};
        }
        const uint64_t start = element->b->integer->getZExtValue();
        const uint64_t length = expr->b->integer->getZExtValue();
        if (!require(start <= element->a->type->length && length <= element->a->type->length - start, expr->range,
                     "slice out of bounds")) {
            return {};
        }
        return {.data = SliceValue{{std::move(array.object), array.place->parts().data() + start}, length}};
    }

    Value sliceOf(const Expr* expr) {
        const Value base = eval(expr->a);
        if (!isRunning()) {
            return {};
        }
        SliceValue slice = base.slice();
        const auto bound = [&](const Expr* node, uint64_t otherwise) -> uint64_t {
            const Value value = node != nullptr && isRunning() ? eval(node) : Value{};
            if (node == nullptr || !isRunning()) {
                return otherwise;
            }
            const APSInt& number = value.number();
            if (number.isNegative() || number.getActiveBits() > 64 || number.getZExtValue() > slice.length) {
                fail(node->range, "slice out of bounds");
                return otherwise;
            }
            return number.getZExtValue();
        };
        const uint64_t low = bound(expr->b, 0);
        const uint64_t high = bound(expr->c, slice.length);
        if (!isRunning() || !require(low <= high, expr->range, "start of the slice is after its end")) {
            return {};
        }
        if (slice.first.place != nullptr) {
            slice.first.place += low;
        }
        slice.length = high - low;
        return {.data = std::move(slice)};
    }

    // ------------------------------------------------------------ operators

    std::string misfit(const Type* type) { return std::format("the result does not fit in {}", toString(type)); }

    /// Does something with each element of a vector, or with any other value itself.
    template <typename Action>
    Value forEachLane(const Type* type, SourceRange range, Action action) {
        if (!type->is(TypeKind::Vector)) {
            return action([](const Value& value, const Type*) -> const Value& { return value; });
        }
        Value::Parts parts;
        for (size_t i = 0; i < type->length && step(range); ++i) {
            parts.push_back(action([i](const Value& value, const Type* whole) -> const Value& {
                return whole->is(TypeKind::Vector) ? value.parts()[i] : value;
            }));
        }
        return isRunning() ? whole(std::move(parts)) : Value{};
    }

    Value unary(const Expr* expr) {
        const Value value = eval(expr->a);
        return isRunning() ? forEachLane(expr->type, expr->range, [&](auto lane) { return unary(expr, lane(value, expr->type)); })
                           : Value{};
    }
    Value unary(const Expr* expr, const Value& value) {
        const Type* const type = laneOf(expr->type);
        switch (expr->unary) {
        case UnaryOperator::Not: return boolean(!value.isTrue());
        case UnaryOperator::Complement: return integer(~value.number());
        default: break;
        }
        if (type->is(TypeKind::Float)) {
            APFloat real = value.real();
            real.changeSign();
            return {.data = std::move(real)};
        }
        const APSInt& number = value.number();
        const bool fits = number.isSigned() ? !number.isMinSignedValue() : number.isZero();
        return require(fits, expr->range, misfit(expr->type)) ? integer(-number) : Value{};
    }

    Value binary(BinaryOperator op, const Type* leftType, const Value& left, const Type* rightType, const Value& right,
                 SourceRange range) {
        if (op == BinaryOperator::Equal || op == BinaryOperator::NotEqual) {
            const bool same = equal(leftType, left, right, range);
            return isRunning() ? boolean(same == (op == BinaryOperator::Equal)) : Value{};
        }
        return forEachLane(leftType, range, [&](auto lane) {
            return binary(op, laneOf(leftType), lane(left, leftType), lane(right, rightType), range);
        });
    }
    /// `type` is that of the left side.
    Value binary(BinaryOperator op, const Type* type, const Value& left, const Value& right, SourceRange range) {
        using enum BinaryOperator;
        if (type->is(TypeKind::Float)) {
            return realBinary(op, left.real(), right.real());
        }
        const APSInt& a = left.number();
        const APSInt& b = right.number();
        const bool isSigned = a.isSigned();
        const auto made = [&](APInt value) { return integer(APSInt(std::move(value), !isSigned)); };
        const auto checked = [&](APInt value, bool overflows) {
            return require(!overflows, range, misfit(type)) ? made(std::move(value)) : Value{};
        };
        bool overflows = false;
        switch (op) {
        case Less: return boolean(a < b);
        case LessEqual: return boolean(a <= b);
        case Greater: return boolean(a > b);
        case GreaterEqual: return boolean(a >= b);
        case BitAnd: return integer(a & b);
        case BitOr: return integer(a | b);
        case BitXor: return integer(a ^ b);
        case WrapAdd: return made(static_cast<const APInt&>(a) + b);
        case WrapSubtract: return made(static_cast<const APInt&>(a) - b);
        case WrapMultiply: return made(static_cast<const APInt&>(a) * b);
        case Add: {
            APInt sum = isSigned ? a.sadd_ov(b, overflows) : a.uadd_ov(b, overflows);
            return checked(std::move(sum), overflows);
        }
        case Subtract: {
            APInt difference = isSigned ? a.ssub_ov(b, overflows) : a.usub_ov(b, overflows);
            return checked(std::move(difference), overflows);
        }
        case Multiply: {
            APInt product = isSigned ? a.smul_ov(b, overflows) : a.umul_ov(b, overflows);
            return checked(std::move(product), overflows);
        }
        case Divide:
        case Remainder: {
            if (!require(!b.isZero(), range, "division by zero")) {
                return {};
            }
            if (op == Remainder) {
                return made(isSigned ? a.srem(b) : a.urem(b));
            }
            APInt quotient = isSigned ? a.sdiv_ov(b, overflows) : a.udiv(b);
            return checked(std::move(quotient), overflows);
        }
        case ShiftLeft:
        case ShiftRight: {
            const bool isGood = !b.isNegative() && b.getActiveBits() <= 32 && b.getZExtValue() < type->bits;
            if (!require(isGood, range, std::format("shift of {} by its width or more", toString(type)))) {
                return {};
            }
            const auto count = static_cast<unsigned>(b.getZExtValue());
            return made(op == ShiftLeft ? a.shl(count) : isSigned ? a.ashr(count) : a.lshr(count));
        }
        default: return {};
        }
    }

    static Value realBinary(BinaryOperator op, APFloat a, const APFloat& b) {
        using enum BinaryOperator;
        const auto order = a.compare(b);
        const bool isLess = order == APFloat::cmpLessThan;
        const bool isGreater = order == APFloat::cmpGreaterThan;
        const bool isSame = order == APFloat::cmpEqual;
        switch (op) {
        case Less: return boolean(isLess);
        case LessEqual: return boolean(isLess || isSame);
        case Greater: return boolean(isGreater);
        case GreaterEqual: return boolean(isGreater || isSame);
        case Add: a.add(b, APFloat::rmNearestTiesToEven); break;
        case Subtract: a.subtract(b, APFloat::rmNearestTiesToEven); break;
        case Multiply: a.multiply(b, APFloat::rmNearestTiesToEven); break;
        case Divide: a.divide(b, APFloat::rmNearestTiesToEven); break;
        default: a.mod(b); break;
        }
        return {.data = std::move(a)};
    }

    bool equal(const Type* type, const Value& left, const Value& right, SourceRange range) {
        if (!step(range)) {
            return false;
        }
        const auto allEqual = [&](const Type* element, const Value* a, const Value* b, uint64_t count) {
            for (uint64_t i = 0; i < count && isRunning(); ++i) {
                if (!equal(element, a[i], b[i], range)) {
                    return false;
                }
            }
            return true;
        };
        switch (type->kind) {
        case TypeKind::Bool:
        case TypeKind::Integer:
        case TypeKind::Character: return left.number() == right.number();
        case TypeKind::Float: return left.real().compare(right.real()) == APFloat::cmpEqual;
        case TypeKind::Type: return std::get<const Type*>(left.data) == std::get<const Type*>(right.data);
        case TypeKind::Function: return std::get<const Function*>(left.data) == std::get<const Function*>(right.data);
        case TypeKind::Pointer: return left.reference().place == right.reference().place;
        case TypeKind::Slice: {
            const SliceValue& a = left.slice();
            const SliceValue& b = right.slice();
            if (a.length != b.length) {
                return false;
            }
            if (a.length == 0) {
                return true;
            }
            return follow(a.first, range) != nullptr && follow(b.first, range) != nullptr &&
                   allEqual(type->element, a.first.place, b.first.place, a.length);
        }
        case TypeKind::Optional: {
            const bool isThere = isPresent(left, type);
            if (isThere != isPresent(right, type)) {
                return false;
            }
            return !isThere || (type->isNullable() ? equal(type->element, left, right, range)
                                                   : equal(type->element, left.parts()[0], right.parts()[0], range));
        }
        case TypeKind::Vector:
        case TypeKind::Array: return allEqual(type->element, left.parts().data(), right.parts().data(), type->length);
        case TypeKind::Enum: {
            if (!type->enumeration->hasPayload) {
                return left.number() == right.number();
            }
            if (left.index != right.index) {
                return false;
            }
            const List<const Type*> payload = type->enumeration->variants[left.index].payload;
            for (size_t i = 0; i < payload.size(); ++i) {
                if (!equal(payload[i], left.parts()[i], right.parts()[i], range)) {
                    return false;
                }
            }
            return true;
        }
        case TypeKind::Struct: {
            const List<Field> fields = type->structure->fields;
            for (size_t i = 0; i < fields.size(); ++i) {
                if (fields[i].isShared) {
                    fail(range, "fields that share their memory cannot be used while compiling");
                }
                if (!isRunning() || !equal(fields[i].type, left.parts()[i], right.parts()[i], range)) {
                    return false;
                }
            }
            return true;
        }
        default: fail(range, "these cannot be compared while compiling"); return false;
        }
    }

    Value convert(const Expr* expr) {
        Value value = eval(expr->a);
        if (!isRunning()) {
            return {};
        }
        const Type* from = withoutEnum(expr->a->type);
        const Type* to = withoutEnum(expr->type);
        switch (expr->conversion) {
        case Conversion::Capture:
        case Conversion::Relax: return value;
        case Conversion::Unwrap: return from->isNullable() ? value : std::move(value.parts()[0]);
        case Conversion::Wrap:
            if (to->isNullable()) {
                return value;
            }
            return whole(single(std::move(value)), 1);
        case Conversion::Succeed: return whole(single(std::move(value)), 0);
        case Conversion::Implement:
            if (expr->table == nullptr) {
                stop(Evaluation::Status::Unknown);
                return {};
            }
            return {.data = InterfaceValue{value.reference(), expr->table}};
        case Conversion::Reinterpret: {
            const auto isPlain = [](const Type* type) { return type->isNumber() || type->is(TypeKind::Character); };
            if (!isPlain(from) || !isPlain(to)) {
                fail(expr->range, "this cannot be read as another type while compiling");
                return {};
            }
            const APInt bits = from->is(TypeKind::Float) ? value.real().bitcastToAPInt() : APInt(value.number());
            if (to->is(TypeKind::Float)) {
                return {.data = APFloat(semantics(to), bits)};
            }
            return integer(APSInt(bits, !to->isSigned));
        }
        case Conversion::Widen:
        case Conversion::Cast:
        case Conversion::Truncate: break;
        }
        if (from->is(TypeKind::Array) || to->is(TypeKind::Array)) {
            return value; // From or to a vector with the same elements.
        }
        return forEachLane(to, expr->range, [&](auto lane) { return convertNumber(lane(value, from), laneOf(from), laneOf(to), expr); });
    }
    static Value::Parts single(Value value) {
        Value::Parts parts;
        parts.push_back(std::move(value));
        return parts;
    }

    Value convertNumber(const Value& value, const Type* from, const Type* to, const Expr* expr) {
        const auto misfits = [&] {
            fail(expr->range, std::format("value does not fit in {}", toString(expr->type)));
            return Value{};
        };
        bool isInexact = false;
        if (from->is(TypeKind::Float)) {
            if (to->is(TypeKind::Float)) {
                APFloat real = value.real();
                real.convert(semantics(to), APFloat::rmNearestTiesToEven, &isInexact);
                return {.data = std::move(real)};
            }
            APSInt number(to->bits, !to->isSigned);
            const auto status = value.real().convertToInteger(number, APFloat::rmTowardZero, &isInexact);
            return status == APFloat::opInvalidOp ? misfits() : integer(std::move(number));
        }
        const APSInt& number = value.number();
        if (to->is(TypeKind::Float)) {
            APFloat real(semantics(to));
            real.convertFromAPInt(number, number.isSigned(), APFloat::rmNearestTiesToEven);
            return {.data = std::move(real)};
        }
        if (expr->type->is(TypeKind::Enum)) {
            for (const Variant& variant : expr->type->enumeration->variants) {
                if (APSInt::isSameValue(*variant.value, number)) {
                    return integer(*variant.value);
                }
            }
            fail(expr->range, std::format("no value of {} has this number", toString(expr->type)));
            return {};
        }
        APSInt changed = number.extOrTrunc(to->is(TypeKind::Bool) ? 1 : to->bits);
        changed.setIsSigned(to->isSigned);
        if (expr->conversion == Conversion::Truncate) {
            return integer(std::move(changed));
        }
        if (!APSInt::isSameValue(changed, number)) {
            return misfits();
        }
        if (to->is(TypeKind::Character) && to->bits == 32) {
            const uint64_t code = changed.getZExtValue();
            if (code > 0x10FFFF || (code >= 0xD800 && code < 0xE000)) {
                return misfits();
            }
        }
        return integer(std::move(changed));
    }

    // ------------------------------------------------------------ calls

    Value callValue(const Expr* expr) {
        const Expr* callee = expr->a;
        const bool isMethod = callee->kind == ExprKind::CallMethod;
        const Function* function = nullptr;
        std::vector<std::shared_ptr<Object>> captures;
        if (!isMethod) {
            const Value target = eval(callee);
            if (!isRunning()) {
                return {};
            }
            if (const auto* capturing = std::get_if<CapturingValue>(&target.data)) {
                function = capturing->function;
                captures = capturing->captures;
            } else {
                function = std::get<const Function*>(target.data);
            }
        }
        Value::Parts arguments;
        for (const Expr* item : expr->items) {
            arguments.push_back(eval(item));
            if (!isRunning()) {
                return {};
            }
        }
        if (isMethod) {
            const InterfaceValue self = std::get<InterfaceValue>(arguments[0].data);
            if (self.table == nullptr) {
                fail(expr->range, "memory has no addresses while compiling");
                return {};
            }
            function = self.table->methods[callee->index];
            if (function == nullptr) {
                stop(Evaluation::Status::Broken); // The type lacks this method.
                return {};
            }
            arguments[0] = {.data = self.self};
        }
        if (!require(function != nullptr, expr->range, "this function was never set")) {
            return {};
        }
        return call(*function, std::move(arguments), expr->range, captures);
    }

    /// Stands in for the functions of `std.memory` that work with bytes, because
    /// values have no bytes here. Everything else there runs as it is written.
    std::optional<Value> manageMemory(const Function& function, const Value::Parts& arguments, SourceRange range) {
        if (function.name == "defaultAllocator") {
            return Value{.data = InterfaceValue{}};
        }
        if (function.name == "tryAllocateItems") {
            const uint64_t count = arguments[1].number().getZExtValue();
            if (!step(range, count)) {
                return Value{};
            }
            const std::shared_ptr<Object> memory =
                makeObject(whole(Value::Parts(static_cast<size_t>(count), garbage(function.arguments[0].type))));
            memory->isAllocated = true;
            return whole(single(Value{.data = SliceValue{{memory, memory->value.parts().data()}, count}}), 1);
        }
        if (function.name == "releaseItems") {
            const SliceValue& items = arguments[1].slice();
            if (items.length == 0) {
                return Value{};
            }
            Object* const memory = items.first.object.get();
            if (follow(items.first, range) != nullptr &&
                require(memory->isAllocated && items.first.place == memory->value.parts().data(), range,
                        "this memory was not allocated")) {
                memory->isAlive = false;
            }
            return Value{};
        }
        return std::nullopt;
    }

    /// Stands in for the function of `std.collections` that reads the bytes of a
    /// key. The number differs from that one, which nothing can notice.
    uint64_t hashOf(const Value& key, SourceRange range) {
        constexpr uint64_t factor = 0x9E3779B97F4A7C15;
        uint64_t hash = key.index + 1;
        const auto add = [&](uint64_t number) { hash = (std::rotl(hash, 23) ^ number) * factor; };
        if (!step(range)) {
            return 0;
        }
        if (const auto* number = std::get_if<APSInt>(&key.data)) {
            add(number->extractBitsAsZExtValue(std::min(64u, number->getBitWidth()), 0));
        } else if (const auto* parts = std::get_if<Value::Parts>(&key.data)) {
            for (const Value& part : *parts) {
                add(hashOf(part, range));
            }
        } else if (const auto* slice = std::get_if<SliceValue>(&key.data)) {
            for (uint64_t i = 0; i < slice->length && follow(slice->first, range) != nullptr; ++i) {
                add(hashOf(slice->first.place[i], range));
            }
        } else {
            fail(range, "a value of this type cannot be a key while compiling");
        }
        return hash ^ hash >> 32;
    }

    /// The mathematical functions of C that `std.mathematics` uses.
    Value calculate(std::string_view name, const Value::Parts& arguments) {
        using One = double (*)(double);
        using Two = double (*)(double, double);
        static const std::map<std::string_view, One> ones = {
            {"sqrt", std::sqrt},   {"cbrt", std::cbrt}, {"exp", std::exp},     {"log", std::log},     {"log2", std::log2},
            {"log10", std::log10}, {"sin", std::sin},   {"cos", std::cos},     {"tan", std::tan},     {"asin", std::asin},
            {"acos", std::acos},   {"atan", std::atan}, {"floor", std::floor}, {"ceil", std::ceil},   {"trunc", std::trunc},
            {"round", std::round}};
        static const std::map<std::string_view, Two> twos = {
            {"pow", std::pow}, {"atan2", std::atan2}, {"hypot", std::hypot}};
        const double first = arguments[0].real().convertToDouble();
        const double calculated = arguments.size() == 1 ? ones.at(name)(first)
                                                    : twos.at(name)(first, arguments[1].real().convertToDouble());
        return {.data = APFloat(calculated)};
    }

    /// What is in memory before anything was stored there. It must not stop the
    /// interpreter if it is used all the same.
    Value garbage(const Type* type) {
        switch (type->kind) {
        case TypeKind::Pointer: return {.data = Reference{}};
        case TypeKind::Slice: return {.data = SliceValue{}};
        case TypeKind::InterfacePointer: return {.data = InterfaceValue{}};
        case TypeKind::Function: return {.data = static_cast<const Function*>(nullptr)};
        case TypeKind::Capturing: return {.data = CapturingValue{}};
        case TypeKind::Vector:
        case TypeKind::Array: return whole(Value::Parts(static_cast<size_t>(type->length), garbage(type->element)));
        case TypeKind::Struct: {
            Value::Parts parts;
            for (const Field& field : type->structure->fields) {
                parts.push_back(garbage(field.type));
            }
            return whole(std::move(parts));
        }
        case TypeKind::Enum: {
            if (!type->enumeration->hasPayload) {
                break;
            }
            Value::Parts parts;
            for (const Type* data : type->enumeration->variants[0].payload) {
                parts.push_back(garbage(data));
            }
            return whole(std::move(parts), 0);
        }
        default: break;
        }
        return zero(type, {});
    }

    Value call(const Function& function, Value::Parts arguments, SourceRange range = {},
               const std::vector<std::shared_ptr<Object>>& captures = {}) {
        // What builds a type can often tell its shape without real arguments.
        const bool buildsType = function.success != nullptr && function.success->is(TypeKind::Type);
        if (function.isAbstract && !(buildsType && prepare(const_cast<Function&>(function)) && !function.isUncertain)) {
            stop(Evaluation::Status::Unknown);
            return {};
        }
        if (function.module != nullptr && function.module->isLibrary && function.module->name == "std.collections" &&
            function.name == "hashOf") {
            const Value* key = follow(arguments[0].reference(), range);
            return key != nullptr ? unsignedNumber(hashOf(*key, range)) : Value{};
        }
        if (function.module != nullptr && function.module->isLibrary && function.module->name == "std.memory") {
            if (std::optional<Value> managed = manageMemory(function, arguments, range)) {
                return std::move(*managed);
            }
        }
        if (function.isExtern && function.module != nullptr && function.module->isLibrary &&
            function.module->name == "std.mathematics") {
            return calculate(function.name, arguments);
        }
        if (function.isExtern) {
            fail(range, std::format("'{}' belongs to C, which cannot run while compiling", function.name));
            return {};
        }
        if (!prepare(const_cast<Function&>(function))) {
            if (function.check == State::Busy) {
                fail(range, std::format("'{}' is needed to check itself", function.name));
            } else {
                stop(Evaluation::Status::Broken);
            }
            return {};
        }
        stepLimit = std::max(stepLimit, function.stepLimit);
        Frame inner;
        inner.function = &function;
        inner.caller = frame;
        inner.callRange = range;
        for (size_t i = 0; i < arguments.size(); ++i) {
            inner.locals[function.parameters[i]] = makeObject(std::move(arguments[i]));
        }
        for (size_t i = 0; i < captures.size(); ++i) {
            inner.locals[function.captures[i]] = captures[i];
        }
        frame = &inner;
        run(function.body);
        frame = inner.caller;
        for (const Local* each : function.captures) {
            inner.locals.erase(each); // Those live on.
        }
        for (const auto& [local, object] : inner.locals) {
            object->isAlive = false;
        }
        if (flow == Flow::Stop) {
            return {};
        }
        flow = Flow::Next;
        if (inner.isFailing || !function.isFallible) {
            return std::move(inner.returned);
        }
        return whole(single(std::move(inner.returned)), 0);
    }

    /// Ends the function with an error of the type `from`.
    void leaveWithError(const Type* from, Value error) {
        if (frame->function == nullptr) {
            stop(Evaluation::Status::Broken);
            return;
        }
        const EnumInfo& to = *frame->function->result->failure->enumeration;
        if (from->enumeration != &to) {
            error = join(*from->enumeration, std::move(error), to);
        }
        frame->returned = whole(single(std::move(error)), 1);
        frame->isFailing = true;
        flow = Flow::Return;
    }

    /// The same error in a set that has all errors of its type.
    static Value join(const EnumInfo& from, Value error, const EnumInfo& to) {
        size_t index = error.index;
        if (!from.hasPayload) {
            index = 0;
            while (*from.variants[index].value != error.number()) {
                ++index;
            }
        }
        const Variant& wanted = from.variants[index];
        size_t place = 0;
        while (to.variants[place].origin != wanted.origin || to.variants[place].originIndex != wanted.originIndex) {
            ++place;
        }
        if (!to.hasPayload) {
            return integer(*to.variants[place].value);
        }
        return whole(from.hasPayload ? std::move(error.parts()) : Value::Parts{}, static_cast<uint32_t>(place));
    }

    // ------------------------------------------------------------ switch

    Value pick(const Expr* expr) {
        const Type* type = expr->a->type;
        const Reference subject = place(expr->a);
        if (!isRunning()) {
            return {};
        }
        for (size_t i = 0; i < expr->branches.size(); ++i) {
            const SwitchBranch& branch = expr->branches[i];
            // The checker has made sure that every value has a branch.
            const bool matches = branch.cases.empty() || i + 1 == expr->branches.size() ||
                                 std::ranges::any_of(branch.cases, [&](const SwitchCase& item) {
                                     return matchesCase(type, *subject.place, item, expr->range);
                                 });
            if (!isRunning()) {
                return {};
            }
            if (!matches) {
                continue;
            }
            for (const SwitchBinding& binding : branch.bindings) {
                Value& data = subject.place->parts()[binding.index];
                declare(binding.local, binding.byPointer ? Value{.data = Reference{subject.object, &data}}
                                                         : read(data, expr->range));
            }
            const llvm::scope_exit ending([&] {
                for (const SwitchBinding& binding : branch.bindings) {
                    endLife(binding.local);
                }
            });
            if (branch.value != nullptr) {
                return eval(branch.value);
            }
            run(branch.body);
            return {};
        }
        return {};
    }

    bool matchesCase(const Type* type, const Value& subject, const SwitchCase& item, SourceRange range) {
        if (item.text != nullptr) {
            const Value text = eval(item.text);
            return isRunning() && equal(type, subject, text, range);
        }
        const APSInt& number = type->is(TypeKind::Enum) && type->enumeration->hasPayload
                                   ? *type->enumeration->variants[subject.index].value
                                   : subject.number();
        return number >= *item.low && number <= *item.high;
    }

    // ------------------------------------------------------------ statements

    void declare(const Local* local, Value value) {
        auto& object = frame->locals[local];
        if (object != nullptr) {
            object->isAlive = false; // From the last time around a loop.
        }
        object = makeObject(std::move(value));
    }
    /// The end of the block that declared the variable, if that was reached.
    void endLife(const Local* local) {
        if (const auto found = frame->locals.find(local); found != frame->locals.end()) {
            found->second->isAlive = false;
            frame->locals.erase(found);
        }
    }

    void run(const Stmt* stmt) {
        if (stmt == nullptr) {
            stop(Evaluation::Status::Broken);
            return;
        }
        if (!step(stmt->range)) {
            return;
        }
        switch (stmt->kind) {
        case StmtKind::Block: runBlock(stmt); break;
        case StmtKind::Local: {
            Value value = eval(stmt->value);
            if (isRunning()) {
                declare(stmt->local, std::move(value));
            }
            break;
        }
        case StmtKind::Assign: assign(stmt); break;
        case StmtKind::Asm: fail(stmt->range, "inline assembly cannot run while compiling"); break;
        case StmtKind::Expr: eval(stmt->value); break;
        case StmtKind::If: {
            const Value condition = eval(stmt->value);
            if (isRunning() && condition.isTrue()) {
                run(stmt->body);
            } else if (isRunning() && stmt->elseBody != nullptr) {
                run(stmt->elseBody);
            }
            break;
        }
        case StmtKind::While:
            while (step(stmt->range)) {
                const size_t temporaries = frame->temporaries.size();
                const Value condition = eval(stmt->value);
                endTemporaries(temporaries);
                if (!isRunning() || !condition.isTrue()) {
                    break;
                }
                run(stmt->body);
                if (!goesOn(stmt)) {
                    break;
                }
            }
            break;
        case StmtKind::ForRange: forRange(stmt); break;
        case StmtKind::ForEach: forEach(stmt); break;
        case StmtKind::Return: {
            Value value = stmt->value != nullptr ? eval(stmt->value) : Value{};
            if (isRunning()) {
                frame->returned = std::move(value);
                frame->isFailing = false;
                flow = Flow::Return;
            }
            break;
        }
        case StmtKind::Fail: {
            Value error = eval(stmt->value);
            if (isRunning()) {
                leaveWithError(stmt->value->type, std::move(error));
            }
            break;
        }
        case StmtKind::Break:
        case StmtKind::Continue:
            frame->target = stmt->loop;
            flow = stmt->kind == StmtKind::Break ? Flow::Break : Flow::Continue;
            break;
        case StmtKind::Defer: break; // Handled by the block around it.
        }
    }

    /// Whether a loop does another round after its body ran.
    bool goesOn(const Stmt* loop) {
        if (flow == Flow::Next) {
            return true;
        }
        if ((flow == Flow::Break || flow == Flow::Continue) && frame->target == loop) {
            const bool isContinue = flow == Flow::Continue;
            flow = Flow::Next;
            return isContinue;
        }
        return false;
    }

    void runBlock(const Stmt* block) {
        std::vector<const Stmt*> defers;
        const size_t temporaries = frame->temporaries.size();
        for (const Stmt* statement : block->statements) {
            if (statement->kind == StmtKind::Defer) {
                defers.push_back(statement);
            } else {
                run(statement);
            }
            if (!isRunning()) {
                break;
            }
        }
        for (size_t i = defers.size(); i-- > 0 && flow != Flow::Stop;) {
            if (defers[i]->onErrorOnly && !(flow == Flow::Return && frame->isFailing)) {
                continue;
            }
            const Flow outer = std::exchange(flow, Flow::Next);
            const Stmt* const target = frame->target;
            run(defers[i]->body);
            if (flow != Flow::Stop) {
                flow = outer;
                frame->target = target;
            }
        }
        for (const Stmt* statement : block->statements) {
            if (statement->kind == StmtKind::Local) {
                endLife(statement->local);
            }
        }
        endTemporaries(temporaries);
    }
    void endTemporaries(size_t first) {
        for (size_t i = first; i < frame->temporaries.size(); ++i) {
            endLife(frame->temporaries[i]);
        }
        frame->temporaries.resize(first);
    }

    /// Whether a value fits, if this is a bit-field.
    bool checkBits(const Field& field, const Value& value, SourceRange range) {
        if (field.bitCount == 0 || fitsBits(value.number(), field)) {
            return true;
        }
        fail(range, std::format("the value does not fit in the {} bits of '{}'", field.bitCount, field.name));
        return false;
    }

    void assign(const Stmt* stmt) {
        const Reference to = place(stmt->target);
        if (!isRunning()) {
            return;
        }
        // The new value may come from code that changes the old one.
        const Value old = stmt->isCompound ? *to.place : Value{};
        Value value = eval(stmt->value);
        if (isRunning() && stmt->isCompound) {
            value = binary(stmt->binary, stmt->target->type, old, stmt->value->type, value, stmt->range);
        }
        if (!isRunning()) {
            return;
        }
        if (to.object->global != nullptr) {
            fail(stmt->range, "a global cannot be changed while compiling");
            return;
        }
        if (const Field* field = bitFieldOf(stmt->target); field != nullptr && !checkBits(*field, value, stmt->range)) {
            return;
        }
        replace(*to.object, *to.place, std::move(value));
    }

    void forRange(const Stmt* stmt) {
        const Value low = eval(stmt->value);
        const Value high = isRunning() ? eval(stmt->end) : Value{};
        if (!isRunning()) {
            return;
        }
        APSInt counter = low.number();
        const APSInt& end = high.number();
        const Type* type = stmt->local->type;
        const llvm::scope_exit ending([&] { endLife(stmt->local); });
        while (stmt->isInclusive ? counter <= end : counter < end) {
            declare(stmt->local, integer(counter));
            run(stmt->body);
            if (!goesOn(stmt) || !step(stmt->range) || counter == end) {
                return;
            }
            ++counter;
            if (type->is(TypeKind::Character) && type->bits == 32 && counter.getZExtValue() == 0xD800) {
                counter = APSInt(APInt(32, 0xE000), true);
            }
        }
    }

    void forEach(const Stmt* stmt) {
        Value value;
        std::shared_ptr<Object> copy;
        const Expr* array = stmt->value->kind == ExprKind::ArraySlice ? stmt->value->a : nullptr;
        if (array != nullptr && !stmt->byPointer && array->kind != ExprKind::Dereference) {
            // Loops over the array as it was when the loop started.
            Value whole = eval(array);
            if (!isRunning()) {
                return;
            }
            copy = makeObject(std::move(whole));
            value = {.data = SliceValue{{copy, copy->value.parts().data()}, array->type->length}};
        } else {
            value = eval(stmt->value);
        }
        if (!isRunning()) {
            return;
        }
        const SliceValue slice = value.slice();
        const llvm::scope_exit ending([&] {
            endLife(stmt->local);
            endLife(stmt->index);
        });
        for (uint64_t i = 0; i < slice.length && step(stmt->range); ++i) {
            if (follow(slice.first, stmt->range) == nullptr) {
                return;
            }
            Value* element = slice.first.place + i;
            declare(stmt->local, stmt->byPointer ? Value{.data = Reference{slice.first.object, element}}
                                                 : read(*element, stmt->range));
            if (stmt->index != nullptr) {
                declare(stmt->index, unsignedNumber(i));
            }
            if (isRunning()) {
                run(stmt->body);
            }
            if (!goesOn(stmt)) {
                return;
            }
        }
    }

    // ------------------------------------------------------------ results

    Expr* make(ExprKind kind, const Type* type, SourceRange range, Expr* a = nullptr) {
        Expr* expr = program.arena.create<Expr>();
        expr->kind = kind;
        expr->type = type;
        expr->range = range;
        expr->a = a;
        return expr;
    }

    Expr* refuse(SourceRange range, std::string problem) {
        fail(range, std::move(problem));
        return nullptr;
    }

    /// Turns a value into a constant of the program. Returns null after a failure.
    Expr* toExpr(const Value& value, const Type* type, SourceRange range) {
        if (!step(range)) {
            return nullptr;
        }
        const auto list = [&](Expr* expr, const auto& typeAt) -> Expr* {
            std::vector<Expr*> items;
            for (size_t i = 0; i < value.parts().size(); ++i) {
                items.push_back(toExpr(value.parts()[i], typeAt(i), range));
                if (items.back() == nullptr) {
                    return nullptr;
                }
            }
            expr->items = program.arena.copy(items);
            return expr;
        };
        switch (type->kind) {
        case TypeKind::Bool:
        case TypeKind::Integer:
        case TypeKind::Character: {
            Expr* expr = make(ExprKind::Integer, type, range);
            expr->integer = &program.integers.emplace_back(value.number());
            return expr;
        }
        case TypeKind::Float: {
            Expr* expr = make(ExprKind::Float, type, range);
            expr->real = &program.reals.emplace_back(value.real());
            return expr;
        }
        case TypeKind::Type: {
            Expr* expr = make(ExprKind::Type, type, range);
            expr->made = std::get<const Type*>(value.data);
            return expr;
        }
        case TypeKind::Function: {
            Expr* expr = make(ExprKind::Function, type, range);
            expr->function = const_cast<Function*>(std::get<const Function*>(value.data));
            return expr;
        }
        case TypeKind::Capturing: {
            const auto* function = std::get_if<const Function*>(&value.data);
            if (function == nullptr) {
                return refuse(range, "the result is a function that uses variables that are gone");
            }
            Expr* expr = make(ExprKind::Convert, type, range, toExpr(value, (*function)->type, range));
            expr->conversion = Conversion::Capture;
            return expr->a != nullptr ? expr : nullptr;
        }
        case TypeKind::Enum: {
            const EnumInfo& info = *type->enumeration;
            Expr* expr = make(ExprKind::Variant, type, range);
            if (info.hasPayload) {
                expr->index = value.index;
                return list(expr, [&](size_t i) { return info.variants[value.index].payload[i]; });
            }
            for (size_t i = 0; i < info.variants.size(); ++i) {
                if (*info.variants[i].value == value.number()) {
                    expr->index = i;
                    return expr;
                }
            }
            return refuse(range, "the result is not a value of its enum");
        }
        case TypeKind::Optional: {
            if (!isPresent(value, type)) {
                return make(ExprKind::Null, type, range);
            }
            Expr* inner = toExpr(type->isNullable() ? value : value.parts()[0], type->element, range);
            if (inner == nullptr) {
                return nullptr;
            }
            Expr* expr = make(ExprKind::Convert, type, range, inner);
            expr->conversion = Conversion::Wrap;
            return expr;
        }
        case TypeKind::Struct: {
            const List<Field> fields = type->structure->fields;
            if (std::ranges::any_of(fields, &Field::isShared)) {
                return refuse(range, "fields that share their memory cannot be used while compiling");
            }
            return list(make(ExprKind::Struct, type, range), [&](size_t i) { return fields[i].type; });
        }
        case TypeKind::Vector:
        case TypeKind::Array: return list(make(ExprKind::Array, type, range), [&](size_t) { return type->element; });
        case TypeKind::Slice: return sliceExpr(value.slice(), type, range);
        case TypeKind::Pointer: return addressOf(value.reference(), type, range);
        case TypeKind::Void: return make(ExprKind::Null, type, range);
        case TypeKind::Result:
            return refuse(range, "the result can be an error, so it needs 'catch'");
        default: return refuse(range, "a value of this type cannot stay in the program");
        }
    }

    Expr* sliceExpr(const SliceValue& slice, const Type* type, SourceRange range) {
        if (slice.length != 0 && follow(slice.first, range) == nullptr) {
            return nullptr;
        }
        const Type* element = type->element;
        const bool isText = (element->is(TypeKind::Character) || element->is(TypeKind::Integer)) &&
                            element->bits == 8 && !element->isSigned;
        if (isText && !type->isMutable) {
            std::string text;
            for (uint64_t i = 0; i < slice.length; ++i) {
                text += static_cast<char>(slice.first.place[i].number().getZExtValue());
            }
            Expr* expr = make(ExprKind::String, type, range);
            expr->text = program.texts.emplace_back(std::move(text));
            return expr;
        }
        if (slice.length == 0 || ((slice.first.object->isAllocated || slice.first.object->isLasting) && !type->isMutable)) {
            // Memory from the heap stays in the program as a constant.
            std::vector<Expr*> items;
            for (uint64_t i = 0; i < slice.length; ++i) {
                items.push_back(toExpr(slice.first.place[i], element, range));
                if (items.back() == nullptr) {
                    return nullptr;
                }
            }
            const Type* whole = program.types.array(element, slice.length);
            Expr* array = make(ExprKind::Array, whole, range);
            array->items = program.arena.copy(items);
            Global& global = program.globals.emplace_back();
            global.name = "memory";
            global.type = whole;
            global.value = array;
            global.state = State::Done;
            Expr* place = make(ExprKind::Global, whole, range);
            place->global = &global;
            if (slice.length != 0) {
                place = make(ExprKind::Element, element, range, place);
                place->b = make(ExprKind::Integer, program.types.usize, range);
                place->b->integer = &program.integers.emplace_back(APSInt(APInt(64, 0), true));
            }
            return sliceFrom(make(ExprKind::Address, program.types.pointer(element, false), range, place), slice.length, type, range);
        }
        Expr* first = addressOf(slice.first, program.types.pointer(element, type->isMutable), range);
        if (first == nullptr) {
            return nullptr;
        }
        return sliceFrom(first, slice.length, type, range);
    }

    Expr* sliceFrom(Expr* first, uint64_t length, const Type* type, SourceRange range) {
        Expr* expr = make(ExprKind::MakeSlice, type, range, first);
        expr->b = make(ExprKind::Integer, program.types.usize, range);
        expr->b->integer = &program.integers.emplace_back(APSInt(APInt(64, length), true));
        return expr;
    }

    Expr* addressOf(const Reference& pointer, const Type* type, SourceRange range) {
        if (!pointer.object->isAlive) {
            return refuse(range, "the result points to a variable that is gone");
        }
        const Global* global = pointer.object->global;
        if (global == nullptr || type->isMutable) {
            return refuse(range, "the result points to memory that exists only while compiling");
        }
        Expr* root = make(ExprKind::Global, global->type, range);
        root->global = const_cast<Global*>(global);
        Expr* place = find(pointer.object->value, pointer.place, root, range);
        return place != nullptr ? make(ExprKind::Address, type, range, place)
                                : refuse(range, "the result points to a part of a global that has no address");
    }

    /// Writes down how to get from a value, whose place is `path`, to a part.
    Expr* find(Value& value, const Value* wanted, Expr* path, SourceRange range) {
        if (&value == wanted) {
            return path;
        }
        auto* parts = std::get_if<Value::Parts>(&value.data);
        const Type* type = path->type;
        if (parts == nullptr || !(type->is(TypeKind::Struct) || type->isRow())) {
            return nullptr;
        }
        const auto child = [&](size_t i) {
            const bool isStruct = type->is(TypeKind::Struct);
            Expr* expr = make(isStruct ? ExprKind::Field : ExprKind::Element,
                              isStruct ? type->structure->fields[i].type : type->element, range, path);
            if (isStruct) {
                expr->index = i;
            } else {
                expr->b = make(ExprKind::Integer, program.types.usize, range);
                expr->b->integer = &program.integers.emplace_back(APSInt(APInt(64, i), true));
            }
            return expr;
        };
        const Value* first = parts->data();
        const std::less_equal<const Value*> isBefore;
        // An empty slice may start at the end of an array.
        if (isBefore(first, wanted) && isBefore(wanted, first + parts->size()) && type->isRow()) {
            return child(static_cast<size_t>(wanted - first));
        }
        for (size_t i = 0; i < parts->size(); ++i) {
            Value& part = (*parts)[i];
            if (&part == wanted || std::holds_alternative<Value::Parts>(part.data)) {
                if (Expr* found = find(part, wanted, child(i), range)) {
                    return found;
                }
            }
        }
        return nullptr;
    }
};

} // namespace

uintptr_t stackAddress() {
#ifdef _MSC_VER
    return reinterpret_cast<uintptr_t>(_AddressOfReturnAddress());
#else
    return reinterpret_cast<uintptr_t>(__builtin_frame_address(0));
#endif
}

Evaluation evaluate(Program& program, const Expr& expr, const PrepareFunction& prepare) {
    return Interpreter(program, prepare).evaluate(expr);
}

Evaluation execute(Program& program, const Function& block, const PrepareFunction& prepare) {
    return Interpreter(program, prepare).execute(block);
}

} // namespace crucio
