#include "semantic/Scopes.h"

#include <algorithm>
#include <climits>
#include <format>
#include <map>
#include <set>
#include <utility>

namespace crucio {

namespace {

// How long something lives is a number: 0 for globals and the heap, 1 for what
// the caller has, and from 2 on for local variables, more for inner blocks. A
// place never holds a pointer to something with a larger number than its own.
// Every function keeps that promise towards its callers, so that one function
// can be checked at a time.
constexpr int always = 0;
constexpr int caller = 1;
constexpr int local = 2;

/// What the pointers in a value may point to. The first value is that of null.
struct Reach {
    /// Of all targets, the one that is gone first.
    int shortest = always;
    const Local* source = nullptr; ///< The variable or parameter that `shortest` is about.
    /// Of a parameter: whether these are not its own pointers, but some that
    /// were read through it.
    bool isContent = true;

    /// Of all targets, the one that lives longest. It decides what may be
    /// stored through the pointer.
    int longest = INT_MAX;
    /// If that is `caller`: the parameter that points there itself, so that
    /// everything read through it lives at least as long. What an inline
    /// function gets may be anywhere, so that is `caller` for it as well.
    const Local* parameter = nullptr;

    bool operator==(const Reach&) const = default;
};

constexpr Reach unscoped = {.longest = always};

Reach either(const Reach& a, const Reach& b) {
    Reach result = a.shortest >= b.shortest ? a : b;
    if (a.shortest == b.shortest && a.shortest != always) {
        result.isContent = a.isContent && b.isContent && a.source == b.source;
    } else if (std::min(a.shortest, b.shortest) != always) {
        result.isContent = false;
    }
    result.longest = std::min(a.longest, b.longest);
    result.parameter = a.longest < b.longest ? a.parameter : b.longest < a.longest ? b.parameter : a.parameter;
    if (a.longest == b.longest && a.parameter != b.parameter) {
        result.longest = always;
        result.parameter = nullptr;
    }
    return result;
}

/// The pointers behind the pointers in a value.
Reach behind(Reach pointer) {
    pointer.isContent = true;
    pointer.longest = always;
    pointer.parameter = nullptr;
    return pointer;
}

struct Place {
    Reach address;
    Reach content;
    const Local* root = nullptr; ///< The variable that the place is a part of.
    bool isEscaping = false;     ///< Whether it is in a field with `@escapes`.
};

class ScopeChecker {
public:
    ScopeChecker(const Function& function, const std::function<void(const Type*)>& prepare)
        : function(function), prepare(prepare) {}

    std::vector<ScopeProblem> run() {
        declareParameters(function, caller);
        // A loop can bring a value back to where the variable was used before,
        // so this repeats until nothing changes. It ends because lifetimes only
        // get worse.
        do {
            hasChanged = false;
            visit(function.body, local);
        } while (hasChanged);
        isReporting = true;
        visit(function.body, local);
        return std::move(problems);
    }

private:
    struct Variable {
        int lifetime = local;
        Reach content;
        int passed = caller; ///< Of a parameter: how long lives what it gets.
    };

    const Function& function;
    const std::function<void(const Type*)>& prepare;
    std::map<const Local*, Variable> variables;
    std::map<const Type*, bool> holders;
    std::map<std::pair<const Type*, const Type*>, bool> reaches; ///< See mayPointInto().
    std::vector<ScopeProblem> problems;
    bool hasChanged = false;
    bool isReporting = false;
    int depth = local;
    int statementDepth = local; ///< Of the block with the statement that is visited.
    int resultDepth = local;    ///< What lives in this depth or deeper is gone after `return`.
    bool isInline = false;      ///< Whether this is inside of an inline function.

    /// What the arguments point to gets the lifetime `passed`, and the
    /// parameters themselves the next one.
    void declareParameters(const Function& declared, int passed) {
        for (const Local* parameter : declared.parameters) {
            Variable& variable = variables[parameter];
            variable.lifetime = passed + 1;
            variable.passed = passed;
            if (!canHold(parameter->type)) {
                continue;
            }
            Reach content = unscoped;
            if (!parameter->isEscaping) {
                content = {.shortest = passed, .source = parameter, .isContent = false, .longest = always};
                if (isPointer(parameter->type)) {
                    content.longest = caller;
                    content.parameter = parameter;
                }
            }
            if (variable.content == Reach{}) {
                variable.content = content;
            } else {
                update(variable, content);
            }
        }
    }

    /// An inline function can run at any time while it is known, but the order
    /// makes no difference here. So its body is one more block, which sees the
    /// variables around it. Its arguments may come from any code that the
    /// function is given to, so they count as gone before anything here is.
    Reach visitCapture(const Expr* expr) {
        const Function& inner = *expr->function;
        reportEscapingParameters(expr);
        const int outerResult = std::exchange(resultDepth, depth + 2);
        const int outerStatement = statementDepth;
        const bool outerInline = std::exchange(isInline, true);
        declareParameters(inner, depth + 1);
        visit(inner.body, depth + 2);
        resultDepth = outerResult;
        statementDepth = outerStatement;
        isInline = outerInline;
        Reach result = unscoped;
        for (const Local* each : inner.captures) {
            const int lifetime = variables[each].lifetime;
            result = either(result, {.shortest = lifetime, .source = each, .isContent = false, .longest = always});
        }
        return result;
    }

    void reportEscapingParameters(const Expr* expr) {
        if (!expr->inUnsafe &&
            std::ranges::any_of(expr->function->parameters, [](const Local* each) { return each->isEscaping; })) {
            report(expr->range,
                   std::format("using '{}' as a value is unsafe, because its type does not show '@escapes'",
                               expr->function->name),
                   "write 'unsafe' before it");
        }
    }

    void report(SourceRange range, std::string message, std::string hint) {
        const auto isKnown = [&](const ScopeProblem& one) { return one.range.begin == range.begin && one.message == message; };
        if (isReporting && std::ranges::none_of(problems, isKnown)) {
            problems.push_back({range, std::move(message), std::move(hint)});
        }
    }

    static bool isPointer(const Type* type) {
        if (type->is(TypeKind::Optional)) {
            type = type->element;
        }
        return type->is(TypeKind::Pointer) || type->is(TypeKind::Slice) || type->is(TypeKind::InterfacePointer);
    }

    /// Whether a value of this type can hold a pointer to a variable. For a
    /// parameter of generic code each use of the code finds that out.
    bool canHold(const Type* type) {
        switch (type->kind) {
        case TypeKind::Pointer:
        case TypeKind::Slice:
        case TypeKind::Capturing:
        case TypeKind::InterfacePointer: return true;
        case TypeKind::Array:
        case TypeKind::Optional: return canHold(type->element);
        case TypeKind::Result: return canHold(type->element) || canHold(type->failure);
        case TypeKind::Struct:
        case TypeKind::Enum: break;
        default: return false;
        }
        const auto [known, isNew] = holders.try_emplace(type, false);
        if (!isNew) {
            return known->second;
        }
        prepare(type);
        bool result = false;
        if (type->is(TypeKind::Struct)) {
            result = type->structure->hidesPointer;
            for (const Field& field : type->structure->fields) {
                result |= !field.isEscaping && canHold(field.type);
            }
        } else {
            for (const Variant& variant : type->enumeration->variants) {
                result |= std::ranges::any_of(variant.payload, [&](const Type* data) { return canHold(data); });
            }
        }
        return holders[type] = result;
    }

    /// Whether a value of the type can be an address inside of a variable of the
    /// type `target`. A resource counts as if what it owns was inside of it. A
    /// pointer to bytes can go anywhere, because `unsafe` code makes such ones.
    bool mayPointInto(const Type* type, const Type* target) {
        const auto [known, isNew] = reaches.try_emplace({type, target}, true);
        if (isNew) {
            std::set<const Type*> parts;
            std::set<const Type*> visited;
            known->second = !addParts(target, parts) || pointsTo(type, parts, visited);
        }
        return known->second;
    }

    /// Collects the types of all that is inside of a value, without what it
    /// points to. Returns false for a resource.
    bool addParts(const Type* type, std::set<const Type*>& parts) {
        if (!parts.insert(type).second) {
            return true;
        }
        const auto addAll = [&](const auto& all) {
            return std::ranges::all_of(all, [&](const Type* one) { return addParts(one, parts); });
        };
        switch (type->kind) {
        case TypeKind::Array:
        case TypeKind::Optional: return addParts(type->element, parts);
        case TypeKind::Result: return addParts(type->element, parts) && addParts(type->failure, parts);
        case TypeKind::Struct:
            prepare(type);
            return (type->structure->declaration == nullptr || !type->structure->declaration->isResource) &&
                   std::ranges::all_of(type->structure->fields, [&](const Field& field) { return addParts(field.type, parts); });
        case TypeKind::Enum:
            prepare(type);
            return (type->enumeration->declaration == nullptr || !type->enumeration->declaration->isResource) &&
                   std::ranges::all_of(type->enumeration->variants, [&](const Variant& variant) { return addAll(variant.payload); });
        default: return true;
        }
    }

    /// Whether a pointer to one of the parts can be found from a value.
    bool pointsTo(const Type* type, const std::set<const Type*>& parts, std::set<const Type*>& visited) {
        if (!visited.insert(type).second) {
            return false;
        }
        switch (type->kind) {
        case TypeKind::Pointer:
        case TypeKind::Slice: {
            const Type* const element = type->element;
            const bool isByte = element->is(TypeKind::Integer) && element->bits == 8 && !element->isSigned;
            return element->is(TypeKind::Void) || isByte || parts.contains(element) || pointsTo(element, parts, visited);
        }
        case TypeKind::Capturing:
        case TypeKind::InterfacePointer: return true;
        case TypeKind::Array:
        case TypeKind::Optional: return pointsTo(type->element, parts, visited);
        case TypeKind::Result: return pointsTo(type->element, parts, visited) || pointsTo(type->failure, parts, visited);
        case TypeKind::Struct:
            prepare(type);
            return type->structure->hidesPointer || std::ranges::any_of(type->structure->fields, [&](const Field& field) {
                       return !field.isEscaping && pointsTo(field.type, parts, visited);
                   });
        case TypeKind::Enum:
            prepare(type);
            return std::ranges::any_of(type->enumeration->variants, [&](const Variant& variant) {
                return std::ranges::any_of(variant.payload, [&](const Type* data) { return pointsTo(data, parts, visited); });
            });
        default: return false;
        }
    }

    void update(Variable& variable, const Reach& value) {
        const Reach merged = either(variable.content, value);
        if (!(merged == variable.content)) {
            variable.content = merged;
            hasChanged = true;
        }
    }

    // ------------------------------------------------------------ values

    /// Goes through an expression, and returns what its value may point to.
    Reach visit(const Expr* expr) {
        if (expr == nullptr) {
            return {};
        }
        const Reach result = reachOf(expr);
        return canHold(expr->type) ? result : Reach{};
    }

    Reach reachOf(const Expr* expr) {
        switch (expr->kind) {
        case ExprKind::String: return unscoped;
        case ExprKind::Local:
        case ExprKind::Global:
        case ExprKind::Dereference:
        case ExprKind::Field:
        case ExprKind::Element:
        case ExprKind::SliceElement: return placeOf(expr).content;
        case ExprKind::Temporary: return placeOf(expr).content;
        case ExprKind::Address:
        case ExprKind::ArraySlice: {
            const Place place = placeOf(expr->a);
            if (expr->a->kind == ExprKind::Temporary) {
                return either(place.address, place.content);
            }
            if (place.root != nullptr && expr->type->isMutable && canHold(expr->a->type)) {
                // Anything that lives long enough may be stored through it.
                Variable& variable = variables[place.root];
                update(variable, {.shortest = variable.lifetime, .source = place.root, .isContent = false, .longest = always});
            }
            return place.address;
        }
        case ExprKind::SliceOf: {
            const Reach result = visit(expr->a);
            visit(expr->b);
            visit(expr->c);
            return result;
        }
        case ExprKind::Function: reportEscapingParameters(expr); return unscoped;
        case ExprKind::Capture: return visitCapture(expr);
        case ExprKind::Convert:
        case ExprKind::Data:
        case ExprKind::Never:
        case ExprKind::Fill: return visit(expr->a);
        case ExprKind::VolatileRead: visit(expr->a); return unscoped;
        case ExprKind::VolatileWrite: visit(expr->a); visit(expr->b); return unscoped;
        case ExprKind::Offset:
        case ExprKind::MakeSlice: {
            const Reach result = visit(expr->a);
            visit(expr->b);
            return result;
        }
        case ExprKind::Try: {
            const Reach result = visit(expr->a);
            if (canHold(expr->a->type->failure)) {
                checkResult(result, expr->range);
            }
            return result;
        }
        case ExprKind::Coalesce: {
            const Reach first = visit(expr->a);
            return either(first, visit(expr->b));
        }
        case ExprKind::If: {
            visit(expr->a);
            const Reach first = visit(expr->b);
            return either(first, visit(expr->c));
        }
        case ExprKind::Struct: return visitStruct(expr);
        case ExprKind::Array:
        case ExprKind::Variant: {
            Reach result;
            for (const Expr* item : expr->items) {
                result = either(result, visit(item));
            }
            return result;
        }
        case ExprKind::Jump: visit(expr->jump, depth); return {};
        case ExprKind::Call: return visitCall(expr);
        case ExprKind::Switch: return visitSwitch(expr);
        case ExprKind::Catch: {
            const Reach value = visit(expr->a);
            if (expr->local != nullptr) {
                declare(expr->local, depth + 1, canHold(expr->local->type) ? value : Reach{});
            }
            ++depth;
            const Reach other = visit(expr->b);
            if (expr->body != nullptr) {
                visit(expr->body, depth);
            }
            --depth;
            return either(value, other);
        }
        default:
            visit(expr->a);
            visit(expr->b);
            visit(expr->c);
            return {};
        }
    }

    Reach visitStruct(const Expr* expr) {
        Reach result;
        for (size_t i = 0; i < expr->items.size(); ++i) {
            const Reach value = visit(expr->items[i]);
            const Field& field = expr->type->structure->fields[i];
            if (!field.isEscaping) {
                result = either(result, value);
            } else if (value.shortest != always && !expr->inUnsafe) {
                reportEscape(value, expr->items[i]->range, std::format("the field '{}' has '@escapes'", field.name));
            }
        }
        return result;
    }

    Reach visitCall(const Expr* expr) {
        const Function* called = nullptr;
        if (expr->a->kind == ExprKind::CallMethod) {
            called = static_cast<const InterfaceInfo*>(expr->items[0]->type->element->info)->slots[expr->a->index];
        } else if (expr->a->kind == ExprKind::Function) {
            called = expr->a->function;
        }
        // A capturing function may give back what it captured.
        Reach result = called == nullptr ? visit(expr->a) : Reach{};
        for (size_t i = 0; i < expr->items.size(); ++i) {
            const Expr* argument = expr->items[i];
            const Reach value = visitArgument(argument);
            result = either(result, called != nullptr ? resultFrom(argument, value, expr->type) : value);
            if (called != nullptr && i < called->parameters.size() && called->parameters[i]->isEscaping &&
                value.shortest != always && !expr->inUnsafe) {
                reportEscape(value, argument->range,
                             std::format("the parameter '{}' of '{}' has '@escapes'", called->parameters[i]->name, called->name));
            }
        }
        if (called != nullptr && called->escapes) {
            return unscoped;
        }
        // It may be a pointer from an argument, or anything read through one.
        result.longest = always;
        result.parameter = nullptr;
        return result;
    }

    /// What the result of a call may point to because of one argument. If that
    /// is the address of a variable, and the result cannot be a pointer into
    /// it, it was read from there: `it.next()` gives what `it` points to.
    Reach resultFrom(const Expr* argument, const Reach& value, const Type* type) {
        while (argument->kind == ExprKind::Convert && argument->conversion != Conversion::Reinterpret) {
            argument = argument->a;
        }
        if ((argument->kind != ExprKind::Address && argument->kind != ExprKind::ArraySlice) ||
            argument->a->kind == ExprKind::Temporary || mayPointInto(type, argument->a->type)) {
            return value;
        }
        const Reach content = placeOf(argument->a).content;
        return canHold(argument->a->type) ? content : Reach{};
    }

    /// The function that is called keeps the same rules, so through an address
    /// it can only store what lives always, or what was there already.
    Reach visitArgument(const Expr* expr) {
        if (expr->kind == ExprKind::Convert && expr->conversion != Conversion::Reinterpret) {
            return visitArgument(expr->a);
        }
        if ((expr->kind != ExprKind::Address && expr->kind != ExprKind::ArraySlice) || !expr->type->isMutable) {
            return visit(expr);
        }
        const Place place = placeOf(expr->a);
        if (place.root != nullptr && canHold(expr->a->type)) {
            update(variables[place.root], unscoped);
        }
        return place.address;
    }

    Reach visitSwitch(const Expr* expr) {
        Place place;
        if (expr->byAddress) {
            place = placeOf(expr->a);
        } else {
            place.content = visit(expr->a);
        }
        Reach result;
        ++depth;
        for (const SwitchBranch& branch : expr->branches) {
            for (const SwitchBinding& binding : branch.bindings) {
                if (binding.local == nullptr) {
                    continue;
                }
                const Type* type = binding.local->type;
                if (binding.byPointer && type->isMutable && place.root != nullptr && canHold(type->element)) {
                    Variable& variable = variables[place.root];
                    update(variable, {.shortest = variable.lifetime, .source = place.root, .isContent = false, .longest = always});
                }
                declare(binding.local, depth,
                        binding.byPointer       ? place.address
                        : canHold(type) ? place.content
                                        : Reach{});
            }
            result = either(result, visit(branch.value));
            if (branch.body != nullptr) {
                visit(branch.body, depth);
            }
        }
        --depth;
        return result;
    }

    // ------------------------------------------------------------ places

    Place placeOf(const Expr* expr) {
        switch (expr->kind) {
        case ExprKind::Local: {
            const Variable& variable = variables[expr->local];
            return {.address = {.shortest = variable.lifetime, .source = expr->local, .isContent = false, .longest = variable.lifetime},
                    .content = variable.content,
                    .root = expr->local};
        }
        case ExprKind::Global: return {unscoped, unscoped};
        case ExprKind::Dereference: {
            const Reach pointer = visit(expr->a);
            return {pointer, behind(pointer)};
        }
        case ExprKind::SliceElement: {
            const Reach pointer = visit(expr->a);
            visit(expr->b);
            return {pointer, behind(pointer)};
        }
        case ExprKind::Element: {
            const Place array = placeOf(expr->a);
            visit(expr->b);
            return array;
        }
        case ExprKind::Field: {
            Place place = placeOf(expr->a);
            if (expr->a->type->structure->fields[expr->index].isEscaping) {
                place.address.longest = always;
                place.address.parameter = nullptr;
                place.content = unscoped;
                place.root = nullptr;
                place.isEscaping = true;
            }
            return place;
        }
        case ExprKind::Temporary: {
            const Reach value = visit(expr->a);
            declare(expr->local, statementDepth, value);
            const Variable& variable = variables[expr->local];
            return {.address = {.shortest = variable.lifetime, .source = expr->local, .isContent = false, .longest = variable.lifetime},
                    .content = variable.content,
                    .root = expr->local};
        }
        case ExprKind::Convert:
            if (expr->conversion == Conversion::Unwrap) {
                return placeOf(expr->a);
            }
            [[fallthrough]];
        default: {
            // A temporary value has no address, but it can have fields.
            const Reach value = visit(expr);
            return {{.shortest = INT_MAX, .longest = always}, value};
        }
        }
    }

    void store(const Expr* target, const Expr* value, bool inUnsafe) {
        const Place place = placeOf(target);
        const Reach reach = visit(value);
        if (place.root != nullptr) {
            const int lifetime = variables[place.root].lifetime;
            if (reach.shortest > lifetime && !inUnsafe) {
                report(value->range,
                       std::format("'{}' would keep a pointer to '{}', which is gone earlier", place.root->name, name(reach)),
                       isPassed(reach) ? "what an inline function is given may be gone after the call"
                                       : std::format("declare '{}' where '{}' is declared, or before it", name(reach), place.root->name));
                return;
            }
            update(variables[place.root], reach);
            return;
        }
        const bool isGood =
            reach.shortest == always || place.address.longest == INT_MAX ||
            (place.address.longest >= local && reach.shortest <= place.address.longest) ||
            // What was read through a parameter lives as long as what the
            // parameter points to.
            (place.address.longest == caller && reach.isContent && place.address.parameter != nullptr &&
             reach.source == place.address.parameter && reach.shortest == variables[reach.source].passed);
        if (!isGood && !inUnsafe) {
            reportEscape(reach, value->range,
                         place.isEscaping ? "this field has '@escapes'" : "the place it is stored in may live longer");
        }
    }

    /// Whether this is about what an inline function was given.
    bool isPassed(const Reach& reach) {
        return reach.source != nullptr && reach.shortest != caller && reach.shortest == variables[reach.source].passed;
    }
    static std::string_view name(const Reach& reach) {
        const std::string_view name = reach.source != nullptr ? reach.source->name : "this";
        return name.substr(0, name.find(" #")); // Hidden variables have a number.
    }

    /// Reports a value that goes to a place where only what lives always may be.
    void reportEscape(const Reach& value, SourceRange range, const std::string& reason) {
        if (value.shortest >= local) {
            report(range, std::format("this may point to '{}', which does not live long enough", name(value)), reason);
        } else {
            report(range,
                   std::format("this may depend on what the caller passed as '{}', which may not live long enough", name(value)),
                   std::format("{}; '@escapes' before the parameter or the field says that it always does", reason));
        }
    }

    /// `return`, or an error that leaves the function.
    void checkResult(const Reach& value, SourceRange range, bool inUnsafe = false) {
        if (value.shortest >= resultDepth) {
            report(range, std::format("the result may point to '{}', which is gone when the function ends", name(value)), "");
        } else if (value.shortest == caller && function.escapes && !isInline && !inUnsafe) {
            report(range,
                   std::format("the result may depend on '{}', but this function has '@escapes'", name(value)),
                   "only what lives always can be returned here");
        }
    }

    // ------------------------------------------------------------ statements

    void declare(const Local* variable, int lifetime, const Reach& value) {
        Variable& known = variables[variable];
        known.lifetime = lifetime;
        update(known, value);
    }

    void visit(const Stmt* stmt, int newDepth) {
        const int outer = std::exchange(depth, newDepth);
        visit(stmt);
        depth = outer;
    }

    void visit(const Stmt* stmt) {
        if (stmt == nullptr) {
            return;
        }
        // What the condition of a loop makes is gone when it runs again.
        const int outer = std::exchange(statementDepth, stmt->kind == StmtKind::While ? depth + 1 : depth);
        visitStatement(stmt);
        statementDepth = outer;
    }

    void visitStatement(const Stmt* stmt) {
        switch (stmt->kind) {
        case StmtKind::Block:
            ++depth;
            for (const Stmt* each : stmt->statements) {
                visit(each);
            }
            --depth;
            break;
        case StmtKind::Local: {
            const Reach value = visit(stmt->value);
            if (value.shortest > depth) {
                report(stmt->value->range,
                       std::format("'{}' would keep a pointer to '{}', which is gone earlier", stmt->local->name, name(value)), "");
            }
            declare(stmt->local, depth, value);
            break;
        }
        case StmtKind::Assign:
            if (stmt->isCompound) {
                placeOf(stmt->target);
                visit(stmt->value);
            } else {
                store(stmt->target, stmt->value, stmt->inUnsafe);
            }
            break;
        case StmtKind::Asm:
            for (const AssemblyOperand& operand : stmt->operands) {
                if (operand.kind == AsmOperand::Kind::In) {
                    visit(operand.value);
                } else if (operand.value != nullptr) {
                    placeOf(operand.value);
                }
            }
            break;
        case StmtKind::ForEach: {
            const Reach slice = visit(stmt->value);
            if (stmt->index != nullptr) {
                declare(stmt->index, depth + 1, {});
            }
            if (stmt->local != nullptr) {
                declare(stmt->local, depth + 1,
                        stmt->byPointer                 ? slice
                        : canHold(stmt->local->type) ? behind(slice)
                                                     : Reach{});
            }
            visit(stmt->body, depth + 1);
            break;
        }
        case StmtKind::ForRange:
            visit(stmt->value);
            visit(stmt->end);
            if (stmt->local != nullptr) {
                declare(stmt->local, depth + 1, {});
            }
            visit(stmt->body, depth + 1);
            break;
        case StmtKind::Return:
        case StmtKind::Fail:
            if (stmt->value != nullptr) {
                checkResult(visit(stmt->value), stmt->value->range, stmt->inUnsafe || stmt->value->inUnsafe);
            }
            break;
        default:
            visit(stmt->value);
            visit(stmt->body, depth + 1);
            visit(stmt->elseBody, depth + 1);
            break;
        }
    }
};

} // namespace

std::vector<ScopeProblem> checkScopes(const Function& function,
                                      const std::function<void(const Type*)>& prepare) {
    return ScopeChecker(function, prepare).run();
}

} // namespace crucio
