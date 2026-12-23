#include "semantic/Moves.h"

#include <algorithm>
#include <format>
#include <map>
#include <set>
#include <utility>

namespace crucio {

namespace {

/// What is known about a variable that holds a resource.
enum class Status : uint8_t {
    Owned, ///< Must still be used up. An optional may be null, too.
    Empty, ///< Known to be null.
    Read,  ///< `self` after its own method read a plain field, which counts as using it up.
    Gone,  ///< Was moved away.
    Maybe, ///< One of the above, depending on the way that led here.
};

Status either(Status a, Status b) {
    if (a == b) {
        return a;
    }
    if (a > b) {
        std::swap(a, b);
    }
    if (a == Status::Owned) {
        return b == Status::Empty ? Status::Owned : Status::Maybe;
    }
    return b;
}

/// A variable, or a field of `self` in a method that uses it up.
using Holder = std::pair<const Local*, int64_t>;
constexpr int64_t whole = -1;

struct Flow {
    std::map<Holder, Status> holders;
    bool isReachable = true;

    bool operator==(const Flow&) const = default;
};

constexpr auto unreachable = [] {
    Flow flow;
    flow.isReachable = false;
    return flow;
};

Flow either(const Flow& a, const Flow& b) {
    if (!a.isReachable || !b.isReachable) {
        return a.isReachable ? a : b;
    }
    Flow result = a;
    for (const auto& [holder, status] : b.holders) {
        const auto [known, isNew] = result.holders.try_emplace(holder, status);
        if (!isNew) {
            known->second = either(known->second, status);
        }
    }
    return result;
}

/// What happens to the value of an expression.
enum class Use : uint8_t {
    Move, ///< It goes somewhere else.
    Look, ///< It is only read or pointed to, and stays.
};

class MoveChecker {
public:
    MoveChecker(const Function& function, const std::function<bool(const Type*)>& isCopyable)
        : function(function), isCopyable(isCopyable) {}

    std::vector<ScopeProblem> run() {
        scopes.emplace_back();
        for (size_t i = 0; i < function.parameters.size(); ++i) {
            const Local* parameter = function.parameters[i];
            if (isCopyable(parameter->type)) {
                continue;
            }
            if (i == 0 && function.owner != nullptr &&
                function.declaration->parameters[0].kind == Parameter::Kind::Self) {
                self = parameter;
                if (parameter->type->is(TypeKind::Struct)) {
                    const List<Field> fields = parameter->type->structure->fields;
                    for (size_t field = 0; field < fields.size(); ++field) {
                        if (!isCopyable(fields[field].type)) {
                            add({parameter, static_cast<int64_t>(field)}, Status::Owned);
                            selfHasResources = true;
                        }
                    }
                }
            }
            add({parameter, whole}, Status::Owned);
        }
        visit(function.body);
        leaveScope(function.body->range, false);
        return std::move(problems);
    }

private:
    struct Scope {
        std::vector<Holder> holders;
        std::vector<const Stmt*> defers;
    };
    struct Loop {
        const Stmt* stmt;
        size_t scopeCount;
        size_t pendingCount;
        Flow exits = unreachable();
        Flow repeats = unreachable();
    };

    const Function& function;
    const std::function<bool(const Type*)>& isCopyable;
    std::vector<ScopeProblem> problems;
    std::vector<Scope> scopes;
    std::vector<Loop> loops;
    std::vector<const Expr*> pending; ///< Resources that wait for the rest of a call or a literal.
    Flow flow;
    const Local* self = nullptr; ///< If this method uses `self` up.
    bool selfHasResources = false;
    std::set<Holder> reported; ///< One error for each is enough.
    int silent = 0; ///< Above zero while it is not known yet how a loop starts.

    void report(SourceRange range, std::string message, std::string hint = {}) {
        const bool isKnown = std::ranges::any_of(problems, [&](const ScopeProblem& each) {
            return each.range.begin == range.begin && each.message == message;
        });
        if (silent == 0 && flow.isReachable && !isKnown) {
            problems.push_back({range, std::move(message), std::move(hint)});
        }
    }

    static std::string name(const Holder& holder) {
        if (holder.second == whole) {
            return std::string(holder.first->name);
        }
        return std::format("{}.{}", holder.first->name,
                           holder.first->type->structure->fields[static_cast<size_t>(holder.second)].name);
    }

    static bool isPlace(const Expr* expr) {
        switch (expr->kind) {
        case ExprKind::Local:
        case ExprKind::Global:
        case ExprKind::Dereference:
        case ExprKind::Element:
        case ExprKind::SliceElement: return true;
        case ExprKind::Field: return isPlace(expr->a);
        case ExprKind::Convert: return expr->conversion == Conversion::Unwrap && isPlace(expr->a);
        default: return false;
        }
    }

    // ------------------------------------------------------------ scopes

    void add(const Holder& holder, Status status) {
        scopes.back().holders.push_back(holder);
        flow.holders[holder] = status;
    }
    void declare(const Local* local, const Expr* value) {
        if (local != nullptr && !isCopyable(local->type)) {
            add({local, whole}, isNull(value) ? Status::Empty : Status::Owned);
        }
    }
    static bool isNull(const Expr* value) { return value != nullptr && value->kind == ExprKind::Null; }

    /// Runs what the scope has deferred, and checks that its resources are gone.
    void finish(const Scope& scope, SourceRange range, bool isError, bool isEnd) {
        // A copy, because the deferred code can have scopes of its own.
        const Scope ending = scope;
        for (size_t i = ending.defers.size(); i-- > 0;) {
            if (isError || !ending.defers[i]->onErrorOnly) {
                visit(ending.defers[i]->body);
            }
        }
        for (const Holder& holder : ending.holders) {
            const Status status = flow.holders[holder];
            if ((status != Status::Owned && status != Status::Maybe) || reported.contains(holder)) {
                continue;
            }
            if (holder.first == self && holder.second == whole && selfHasResources) {
                continue; // Its fields are looked at one by one.
            }
            if (holder.first == self && holder.second != whole && flow.holders[{self, whole}] == Status::Gone) {
                continue;
            }
            const std::string how = status == Status::Maybe ? " on every path" : "";
            if (isEnd) {
                report(holder.first->range.end != 0 ? holder.first->range : range,
                       std::format("'{}' is a resource and is not used up{}", name(holder), how),
                       "release it, for example with 'defer', or pass it on");
            } else {
                report(range, std::format("the resource '{}' is not used up{} when this leaves its block", name(holder), how),
                       "release it with 'defer', or before this");
            }
        }
    }

    void leaveScope(SourceRange range, bool isError) {
        if (flow.isReachable) {
            finish(scopes.back(), range, isError, true);
        }
        for (const Holder& holder : scopes.back().holders) {
            flow.holders.erase(holder);
        }
        scopes.pop_back();
    }

    /// What is known after a jump out of all scopes but the first `count`. The
    /// code after the jump is not affected.
    Flow leave(size_t count, size_t pendingCount, SourceRange range, bool isError) {
        if (pending.size() > pendingCount) {
            report(range, "this can leave while another part of the same expression holds a resource, which would be lost",
                   "store that resource in a variable first");
        }
        const Flow before = flow;
        const std::vector<Scope> all = scopes;
        while (scopes.size() > count && flow.isReachable) {
            const Scope scope = scopes.back();
            finish(scope, range, isError, false);
            for (const Holder& holder : scope.holders) {
                flow.holders.erase(holder);
            }
            scopes.pop_back();
        }
        scopes = all;
        return std::exchange(flow, before);
    }

    // ------------------------------------------------------------ places

    /// The variable or the field of `self` that a place is, if it is followed.
    const Expr* rootOf(const Expr* place) const {
        while (place->kind == ExprKind::Field || place->kind == ExprKind::Element || place->kind == ExprKind::Convert) {
            place = place->a;
        }
        return place;
    }
    Status* find(const Expr* place, Holder& holder) {
        if (place->kind == ExprKind::Convert && place->conversion == Conversion::Unwrap) {
            place = place->a;
        }
        if (place->kind == ExprKind::Local) {
            holder = {place->local, whole};
        } else if (place->kind == ExprKind::Field && place->a->kind == ExprKind::Local) {
            holder = {place->a->local, static_cast<int64_t>(place->index)};
        } else {
            return nullptr;
        }
        const auto found = flow.holders.find(holder);
        return found != flow.holders.end() ? &found->second : nullptr;
    }

    bool requirePresent(const Holder& holder, Status status, SourceRange range) {
        if (status == Status::Gone || status == Status::Maybe) {
            report(range, std::format("'{}' {}been used up", name(holder), status == Status::Maybe ? "may already have " : "has already "));
            if (silent == 0) {
                reported.insert(holder);
            }
            return false;
        }
        return true;
    }

    /// Uses a place without taking the value away.
    void look(const Expr* place) {
        switch (place->kind) {
        case ExprKind::Local:
        case ExprKind::Global: break;
        case ExprKind::Dereference:
        case ExprKind::SliceElement:
            visit(place->a, Use::Move);
            visit(place->b, Use::Move);
            return;
        case ExprKind::Element:
            visit(place->b, Use::Move);
            look(place->a);
            return;
        case ExprKind::Convert:
        case ExprKind::Field: {
            Holder holder;
            if (const Status* status = find(place, holder); status != nullptr && holder.second != whole) {
                if (requirePresent({holder.first, whole}, flow.holders[{holder.first, whole}], place->range)) {
                    requirePresent(holder, *status, place->range);
                }
                return;
            }
            look(place->a);
            return;
        }
        default:
            // A part of a temporary value, and the rest is lost.
            visit(place, Use::Move);
            if (!isCopyable(place->type)) {
                report(place->range, "this resource is not used up", "keep it in a variable, and release that");
            }
            return;
        }
        if (place->kind == ExprKind::Local) {
            useWhole(place->local, place->range);
        }
    }

    /// Uses a variable without taking the value away.
    void useWhole(const Local* variable, SourceRange range) {
        const auto found = flow.holders.find({variable, whole});
        if (found != flow.holders.end() && requirePresent(found->first, found->second, range) && variable == self) {
            found->second = Status::Read;
        }
    }

    /// Takes a resource out of a place.
    void take(const Expr* place) {
        Holder holder;
        if (Status* status = find(place, holder)) {
            if (holder.second != whole && !requirePresent({holder.first, whole}, flow.holders[{holder.first, whole}], place->range)) {
                return;
            }
            if (requirePresent(holder, *status, place->range) && holder.second == whole && holder.first == self) {
                // It is no longer whole after one of its fields was moved.
                for (auto& [other, each] : flow.holders) {
                    if (other.first == self && other.second != whole && requirePresent(other, each, place->range)) {
                        each = Status::Gone;
                    }
                }
            }
            flow.holders[holder] = Status::Gone;
            return;
        }
        look(place);
        if (!place->inUnsafe) {
            const char* const where = place->kind == ExprKind::Local             ? "a function around this one"
                                      : rootOf(place)->kind == ExprKind::Global  ? "a global"
                                      : place->kind == ExprKind::Field           ? "a field"
                                      : place->kind == ExprKind::Element || place->kind == ExprKind::SliceElement
                                          ? "an array"
                                          : "a pointer";
            report(place->range, std::format("a resource cannot be moved out of {}", where),
                   "use a pointer to it, or 'replaceValue' to put another value there");
        }
    }

    // ------------------------------------------------------------ values

    void visit(const Expr* expr, Use use) {
        if (expr == nullptr || !flow.isReachable) {
            return;
        }
        if (isPlace(expr)) {
            if (use == Use::Move && !isCopyable(expr->type)) {
                take(expr);
            } else {
                look(expr);
            }
            return;
        }
        switch (expr->kind) {
        case ExprKind::Temporary: visit(expr->a, Use::Move); break;
        case ExprKind::Field:
        case ExprKind::Element:
        case ExprKind::Address:
        case ExprKind::ArraySlice: look(expr->a); visit(expr->b, Use::Move); break;
        case ExprKind::Binary:
            visit(expr->a, Use::Look);
            visit(expr->b, Use::Look);
            break;
        case ExprKind::And:
        case ExprKind::Or: {
            visit(expr->a, Use::Move);
            const Flow before = flow;
            refine(expr->a, expr->kind == ExprKind::And);
            visit(expr->b, Use::Move);
            flow = either(before, flow);
            break;
        }
        case ExprKind::If: {
            visit(expr->a, Use::Move);
            const Flow before = flow;
            refine(expr->a, true);
            visit(expr->b, use);
            const Flow first = std::exchange(flow, before);
            refine(expr->a, false);
            visit(expr->c, use);
            flow = either(first, flow);
            break;
        }
        case ExprKind::Coalesce: {
            visit(expr->a, Use::Move);
            const Flow before = flow;
            visit(expr->b, use);
            flow = either(before, flow);
            break;
        }
        case ExprKind::Fill:
            visit(expr->a, Use::Move);
            if (!isCopyable(expr->a->type) && expr->type->length > 1) {
                report(expr->range, "a resource cannot be repeated");
            }
            break;
        case ExprKind::Call:
            visit(expr->a, Use::Look);
            visitItems(expr);
            if (expr->type->is(TypeKind::Never)) {
                flow.isReachable = false;
            }
            break;
        case ExprKind::Try:
            visit(expr->a, Use::Move);
            leave(0, 0, expr->range, true);
            break;
        case ExprKind::Catch: {
            visit(expr->a, Use::Move);
            const Flow before = flow;
            scopes.emplace_back();
            declare(expr->local, nullptr);
            visit(expr->b, use);
            if (expr->body != nullptr) {
                visit(expr->body);
            }
            leaveScope(expr->range, false);
            flow = either(before, flow);
            break;
        }
        case ExprKind::Switch: visitSwitch(expr, use); break;
        case ExprKind::Capture:
            for (const Local* each : expr->function->captures) {
                useWhole(each, expr->range);
            }
            break;
        case ExprKind::Jump: visit(expr->jump); break;
        default:
            visit(expr->a, Use::Move);
            visit(expr->b, Use::Move);
            visit(expr->c, Use::Move);
            visitItems(expr);
            break;
        }
    }

    void visitItems(const Expr* expr) {
        const size_t before = pending.size();
        for (const Expr* item : expr->items) {
            visit(item, Use::Move);
            if (item != nullptr && !isCopyable(item->type) && !isNull(item)) {
                pending.push_back(item);
            }
        }
        pending.resize(before);
    }

    /// Learns from a condition which variables are null.
    void refine(const Expr* condition, bool isTrue) {
        if (condition->kind == ExprKind::Unary && condition->unary == UnaryOperator::Not) {
            refine(condition->a, !isTrue);
        } else if (condition->kind == (isTrue ? ExprKind::And : ExprKind::Or)) {
            refine(condition->a, isTrue);
            refine(condition->b, isTrue);
        } else if (condition->kind == ExprKind::Binary &&
                   condition->binary == (isTrue ? BinaryOperator::Equal : BinaryOperator::NotEqual)) {
            const Expr* place = isNull(condition->b) ? condition->a : isNull(condition->a) ? condition->b : nullptr;
            Holder holder;
            if (place != nullptr) {
                if (Status* status = find(place, holder); status != nullptr && *status == Status::Owned) {
                    *status = Status::Empty;
                }
            }
        }
    }

    void visitSwitch(const Expr* expr, Use use) {
        const Type* type = expr->a->type;
        const bool isResource = !isCopyable(type);
        bool takes = isResource && !isPlace(expr->a);
        for (const SwitchBranch& branch : expr->branches) {
            takes |= std::ranges::any_of(branch.bindings, [&](const SwitchBinding& binding) {
                return binding.local != nullptr && !binding.byPointer && !isCopyable(binding.local->type);
            });
        }
        visit(expr->a, takes ? Use::Move : Use::Look);
        const Flow before = flow;
        Flow result = unreachable();
        std::vector<bool> covered(type->is(TypeKind::Enum) ? type->enumeration->variants.size() : 0);
        for (const SwitchBranch& branch : expr->branches) {
            flow = before;
            if (takes && type->is(TypeKind::Enum)) {
                checkBranch(expr, branch, covered);
            }
            scopes.emplace_back();
            for (const SwitchBinding& binding : branch.bindings) {
                declare(binding.local, nullptr);
            }
            visit(branch.value, use);
            if (branch.body != nullptr) {
                visit(branch.body);
            }
            leaveScope(expr->range, false);
            result = either(result, flow);
        }
        flow = result;
    }

    /// Makes sure that a branch gets hold of all resources in the value.
    void checkBranch(const Expr* expr, const SwitchBranch& branch, std::vector<bool>& covered) {
        const List<Variant> variants = expr->a->type->enumeration->variants;
        for (size_t i = 0; i < variants.size(); ++i) {
            const bool matches = std::ranges::any_of(branch.cases, [&](const SwitchCase& each) {
                return each.low != nullptr && *variants[i].value >= *each.low && *variants[i].value <= *each.high;
            });
            if (branch.cases.empty() ? covered[i] : !matches) {
                continue;
            }
            covered[i] = true;
            for (size_t data = 0; data < variants[i].payload.size(); ++data) {
                const bool isBound = std::ranges::any_of(branch.bindings, [&](const SwitchBinding& binding) {
                    return binding.variant == i && binding.index == data && !binding.byPointer;
                });
                if (!isBound && !isCopyable(variants[i].payload[data])) {
                    report({expr->range.begin, expr->range.begin + 6},
                           std::format("this 'switch' loses the resource in '.{}'", variants[i].name), "give it a name");
                }
            }
        }
    }

    // ------------------------------------------------------------ statements

    void visit(const Stmt* stmt) {
        if (stmt == nullptr || !flow.isReachable) {
            return;
        }
        switch (stmt->kind) {
        case StmtKind::Block:
            scopes.emplace_back();
            for (const Stmt* each : stmt->statements) {
                visit(each);
            }
            leaveScope({stmt->range.end - 1, stmt->range.end}, false);
            break;
        case StmtKind::Local:
            visit(stmt->value, Use::Move);
            declare(stmt->local, stmt->value);
            break;
        case StmtKind::Assign: assign(stmt); break;
        case StmtKind::Asm:
            for (const AssemblyOperand& operand : stmt->operands) {
                if (operand.value != nullptr) {
                    visit(operand.value, Use::Look);
                }
            }
            break;
        case StmtKind::Expr:
            visit(stmt->value, Use::Move);
            if (!isCopyable(stmt->value->type) && !stmt->inUnsafe) {
                report(stmt->value->range, "this resource is not used up", "keep it in a variable, and release that");
            }
            break;
        case StmtKind::If: {
            visit(stmt->value, Use::Move);
            const Flow before = flow;
            refine(stmt->value, true);
            visit(stmt->body);
            const Flow first = std::exchange(flow, before);
            refine(stmt->value, false);
            visit(stmt->elseBody);
            flow = either(first, flow);
            break;
        }
        case StmtKind::While:
        case StmtKind::ForRange:
        case StmtKind::ForEach: visitLoop(stmt); break;
        case StmtKind::Return:
        case StmtKind::Fail:
            visit(stmt->value, Use::Move);
            leave(0, 0, stmt->range, stmt->kind == StmtKind::Fail);
            flow.isReachable = false;
            break;
        case StmtKind::Break:
        case StmtKind::Continue: {
            const auto loop = std::ranges::find(loops, stmt->loop, &Loop::stmt);
            if (loop != loops.end()) {
                const Flow left = leave(loop->scopeCount, loop->pendingCount, stmt->range, false);
                Flow& target = stmt->kind == StmtKind::Break ? loop->exits : loop->repeats;
                target = either(target, left);
            }
            flow.isReachable = false;
            break;
        }
        case StmtKind::Defer: scopes.back().defers.push_back(stmt); break;
        }
    }

    void assign(const Stmt* stmt) {
        if (stmt->isCompound || isCopyable(stmt->target->type)) {
            look(stmt->target);
            visit(stmt->value, Use::Move);
            return;
        }
        visit(stmt->value, Use::Move);
        Holder holder;
        if (Status* status = find(stmt->target, holder)) {
            if (*status == Status::Owned || *status == Status::Maybe || *status == Status::Read) {
                report(stmt->range, std::format("'{}' {} a resource, which would be lost", name(holder),
                                                *status == Status::Maybe ? "may still hold" : "still holds"),
                       "release it first");
            }
            *status = isNull(stmt->value) ? Status::Empty : Status::Owned;
            return;
        }
        look(stmt->target);
        if (!stmt->inUnsafe) {
            report(stmt->range, "the resource that was here would be lost", "use 'replaceValue', which returns it");
        }
    }

    void visitLoop(const Stmt* stmt) {
        if (stmt->kind != StmtKind::While) {
            visit(stmt->value, Use::Look);
            visit(stmt->end, Use::Move);
        }
        // What is known at the start holds for every round, so it is worked out
        // first. It can only get less, so that ends.
        Flow start = flow;
        ++silent;
        while (true) {
            const Flow after = either(start, round(stmt, start).first);
            if (after == start) {
                break;
            }
            start = after;
        }
        --silent;
        flow = round(stmt, start).second;
    }

    /// Goes through a loop once. Returns what is known when it starts again,
    /// and when it ends.
    std::pair<Flow, Flow> round(const Stmt* stmt, const Flow& start) {
        flow = start;
        loops.push_back({stmt, scopes.size(), pending.size()});
        Flow ended = start;
        if (stmt->kind == StmtKind::While) {
            visit(stmt->value, Use::Move);
            ended = flow;
            refine(stmt->value, false);
            std::swap(ended, flow);
            refine(stmt->value, true);
            if (stmt->value->kind == ExprKind::Integer && !stmt->value->integer->isZero()) {
                ended.isReachable = false;
            }
        }
        visit(stmt->body);
        const Loop loop = std::move(loops.back());
        loops.pop_back();
        return {either(flow, loop.repeats), either(ended, loop.exits)};
    }
};

} // namespace

std::vector<ScopeProblem> checkMoves(const Function& function,
                                     const std::function<bool(const Type*)>& isCopyable) {
    return MoveChecker(function, isCopyable).run();
}

} // namespace crucio
