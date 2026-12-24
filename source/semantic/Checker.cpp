#include "semantic/Checker.h"

#include "c/Calls.h"

#include "Library.h"
#include "comptime/Interpreter.h"
#include "semantic/Moves.h"
#include "semantic/NameStyle.h"
#include "semantic/Registers.h"
#include "semantic/Scopes.h"
#include "syntax/Walk.h"

#include <llvm/ADT/SmallString.h>
#include <llvm/ADT/StringExtras.h>
#include <llvm/Support/Error.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/Path.h>
#include <llvm/Support/thread.h>

#include <algorithm>
#include <array>
#include <bit>
#include <format>
#include <optional>
#include <set>
#include <unordered_map>
#include <utility>

namespace crucio {

namespace {

using llvm::APFloat;
using llvm::APInt;
using llvm::APSInt;

// Arithmetic on literals happens in this width, so it does not overflow for
// any value that a type can hold.
constexpr unsigned literalBits = 256;

constexpr uint64_t largestArray = uint64_t{1} << 47;

const llvm::fltSemantics& semanticsOf(const Type* type) {
    switch (type->bits) {
    case 16: return APFloat::IEEEhalf();
    case 32: return APFloat::IEEEsingle();
    case 64: return APFloat::IEEEdouble();
    default: return APFloat::IEEEquad();
    }
}

class Checker {
public:
    Checker(ModuleSet& set, Headers& headers, Program& program, Index* index)
        : set(set), headers(headers), program(program), types(program.types), noted(index) {}

    void run() {
        program.file = set.modules[0].file.get();
        loadCore();
        for (Module& item : set.modules) {
            module = &item;
            for (const Node* node : item.tree.items) {
                declareItem(node, false);
            }
        }
        if (module = &set.modules[0]; module->projects != nullptr) {
            checkProjectFile();
        }
        // Generic code is checked once for all arguments, before it is used.
        for (size_t i = 0; i < templates.size(); ++i) {
            makeIdentity(templates[i]);
        }
        for (size_t i = 0; i < program.functions.size(); ++i) {
            makeIdentity(program.functions[i]);
        }
        for (Module& item : set.modules) {
            module = &item;
            for (auto& [name, symbol] : symbols()) {
                resolveAlias(name, symbol);
            }
        }
        // By index, because C headers, generic code and sets of errors add more.
        for (size_t i = 0; i < program.structs.size(); ++i) {
            resolveStruct(program.structs[i]);
        }
        for (size_t i = 0; i < program.enums.size(); ++i) {
            resolveEnum(program.enums[i]);
        }
        for (size_t i = 0; i < pendingArrays.size(); ++i) {
            const PendingArray array = pendingArrays[i];
            module = array.module;
            checkArraySize(array.type, array.range);
        }
        structsDone = true;
        // Checking one thing can make new ones out of generic code.
        size_t known = 0;
        do {
            foundUse = false;
            known = declarationCount();
            for (size_t i = 0; i < program.structs.size(); ++i) {
                resolveStruct(program.structs[i]);
                checkFieldDefaults(program.structs[i]);
                checkConformance(program.structs[i]);
            }
            for (size_t i = 0; i < program.enums.size(); ++i) {
                resolveEnum(program.enums[i]);
                checkConformance(program.enums[i]);
            }
            for (size_t i = 0; i < program.interfaces.size(); ++i) {
                resolveInterface(program.interfaces[i]);
            }
            for (size_t i = 0; i < program.parameters.size(); ++i) {
                resolveParameter(program.parameters[i]);
            }
            for (size_t i = 0; i < program.functions.size(); ++i) {
                makeIdentity(program.functions[i]);
                resolveSignature(program.functions[i]);
            }
            for (size_t i = 0; i < program.globals.size(); ++i) {
                resolveGlobal(program.globals[i]);
            }
            for (size_t i = 0; i < program.functions.size(); ++i) {
                Function& function = program.functions[i];
                const bool isOther = function.isAbstract &&
                                     ((!function.arguments.empty() && !function.isIdentity) ||
                                      (function.owner != nullptr && !function.owner->arguments.empty() &&
                                       !function.owner->isIdentity));
                // A method of a type with real arguments is looked at when it is
                // used. The type itself was checked for all arguments.
                const bool isUnused = function.owner != nullptr && !function.owner->arguments.empty() &&
                                      !function.owner->isAbstract && !function.isUsed;
                if (!isOther && !isUnused) {
                    checkBody(function);
                }
            }
        } while (foundUse || known != declarationCount());
        for (const auto& [place, block] : blocks) {
            const Visit visit(*this, place, nullptr);
            runBlock(*block);
        }
        for (StructInfo& info : program.structs) {
            if (!info.isAbstract) {
                layoutOf(info); // The rest of the compiler needs it.
            }
        }
        module = &set.modules[0];
        checkMain();
        reportUnusedImports();
        for (Module& item : set.modules) {
            checkNameStyle(item);
        }
    }

private:
    ModuleSet& set;
    Headers& headers;
    Program& program;
    TypeTable& types;
    Index* const noted; ///< Null unless an editor asks.

    /// What a name in the module stands for.
    /// A type or alias with parameters. Each set of arguments makes a new type.
    struct Template {
        const Node* node;
        Module* module;
        List<GenericParameter> parameters;
        std::map<std::string, const Type*> instances;
        bool hasIdentity = false;
    };
    std::deque<Template> templates;
    std::map<const Function*, std::map<std::string, Function*>> functionInstances;
    std::set<const Function*> withIdentity;
    std::vector<std::pair<Module*, const Block*>> blocks; ///< Those outside of functions.
    std::deque<Function> comptimeBlocks;
    size_t errorsFound = 0; ///< Even those that are not shown.
    size_t unknownsFound = 0; ///< Expressions without a type in generic code.
    std::deque<Global> abstractGlobals; ///< With values that depend on a parameter.
    uint64_t unknownValues = 0; ///< How many value parameters have been given a number.
    std::map<std::pair<const TypeInfo*, const TypeInfo*>, MethodTable*> methodTables;

    struct Symbol {
        Function* function = nullptr;
        Global* global = nullptr;
        const Type* type = nullptr;
        const AliasDecl* alias = nullptr;
        struct Template* generic = nullptr; ///< A type with parameters.
        const Node* import = nullptr;
        Expr* value = nullptr; ///< A constant from a C header.
        std::string problem{}; ///< Why a name from a C header cannot be used.
        bool isPublic = false;
        SourceRange range{};
        bool isBusy = false;
        bool isUsed = false;
    };
    using Symbols = std::map<std::string_view, Symbol>;
    std::map<const Module*, Symbols> symbolsOf;
    Module* module = nullptr; ///< Where the code being checked is.
    Symbols& symbols() { return symbolsOf[module]; }

    struct Loop {
        Stmt* stmt;
        std::string_view label;
        bool hasBreak = false;
        /// What was known at each `break`, reduced to what they agree on.
        std::vector<const Local*> atBreak;
    };

    /// The state while checking one function.
    struct Body {
        Function* function = nullptr;
        std::vector<Local*> locals;
        std::vector<Loop> loops;
        /// Immutable optional locals that are known not to be null here.
        std::vector<const Local*> present;
        bool isReachable = true;
        bool reportedUnreachable = false;
        bool inUnsafe = false;
        /// Whether a `comptime if` could not be decided, because the code is
        /// generic. Then it is not known what comes after it.
        bool isUncertain = false;
        /// Whether a `comptime if` is why this place is not reachable. Then what
        /// follows is left out.
        bool isCutOff = false;
        /// How many of `locals` belong to the function around code that runs while
        /// compiling. Only their constants can be used.
        size_t outerLocals = 0;
        /// Inside `defer`, the number of loops outside of it, or -1.
        int deferLoops = -1;
        /// Locals that a pointer in an arm of a `switch` points into.
        std::vector<const Local*> locked;
        /// Whether a type can be a value here.
        bool buildsType = false;
    };
    Body body;

    /// Moves to the place of a declaration, and back at the end of the scope.
    class Visit {
    public:
        Visit(Checker& checker, Module* module, TypeInfo* type, const GenericArguments* arguments = nullptr)
            : checker(checker), outerModule(std::exchange(checker.module, module)),
              outerType(std::exchange(checker.currentType, type)),
              outerArguments(std::exchange(checker.currentArguments, arguments)),
              outerBody(std::exchange(checker.body, Body{})) {}
        Visit(const Visit&) = delete;
        Visit& operator=(const Visit&) = delete;
        ~Visit() {
            checker.module = outerModule;
            checker.currentType = outerType;
            checker.currentArguments = outerArguments;
            checker.body = std::move(outerBody);
        }

    private:
        Checker& checker;
        Module* outerModule;
        TypeInfo* outerType;
        const GenericArguments* outerArguments;
        Body outerBody;
    };

    /// Where a function was used first.
    struct UsePlace {
        Module* module = nullptr;
        SourceRange range;
        const Function* user = nullptr; ///< May be null.
    };
    std::unordered_map<const Function*, UsePlace> usePlaces;

    /// Where code outside of the library needed the function that is checked now.
    const UsePlace* outerUse() const {
        const Function* function = body.function;
        for (int i = 0; i < 100; ++i) {
            const auto use = usePlaces.find(function);
            if (use == usePlaces.end() || !use->second.module->isLibrary) {
                return use != usePlaces.end() ? &use->second : nullptr;
            }
            function = use->second.user;
        }
        return nullptr;
    }

    /// What surrounds an inline function.
    struct InlineContext {
        TypeInfo* type = nullptr;
        std::vector<Local*> locals;
        std::vector<const Local*> present;
        std::vector<const Local*> locked;
        /// What it uses, and where it does so first.
        std::vector<std::pair<Local*, SourceRange>> captures;
    };
    std::map<const Function*, InlineContext> inlineContexts;
    std::unordered_map<const Node*, FunctionDecl*> inlineDeclarations;

    struct PendingArray {
        const Type* type;
        SourceRange range;
        Module* module;
    };
    /// Array types met before all structs were known, whose size is still to be
    /// checked.
    std::vector<PendingArray> pendingArrays;
    bool structsDone = false;
    std::map<std::vector<const Type*>, const Type*> errorSets;
    /// How many bodies are being checked, each because the last one needs its errors.
    int bodyDepth = 0;
    std::map<std::string_view, const Function*> exported;
    TypeInfo* currentType = nullptr;
    /// The arguments of the generic function or alias around the code.
    const GenericArguments* currentArguments = nullptr;
    /// The expression that is being called, rather than used as a value.
    const Node* calledNode = nullptr;
    /// The place that is being replaced, rather than read.
    const Node* assignedNode = nullptr;

    // ------------------------------------------------------------ helpers

    SourceRange rangeOf(const Node* node) const {
        const auto& tokens = module->tree.source.tokens;
        const uint32_t begin = tokens[node->firstToken].range.begin;
        if (node->endToken <= node->firstToken) {
            return {begin, begin};
        }
        return {begin, tokens[node->endToken - 1].range.end};
    }
    SourceRange rangeOf(const Name& name) const { return module->tree.source.tokens[name.token].range; }

    template <typename... Parts>
    void error(SourceRange range, std::format_string<Parts...> message, Parts&&... parts) {
        errorWithHint(range, std::format(message, std::forward<Parts>(parts)...), {});
    }
    void errorWithHint(SourceRange range, std::string message, std::string hint) {
        ++errorsFound;
        const std::string place = instanceName();
        if (!place.empty()) {
            // The same mistake shows up again for each set of arguments.
            if (module->diagnostics.hasErrorAt(range)) {
                return;
            }
            hint += std::format("{}this is in '{}'", hint.empty() ? "" : "; ", place);
        }
        module->diagnostics.error(range, std::move(message), std::move(hint));
    }
    /// The generic code being checked with real arguments, or an empty text.
    std::string instanceName() const {
        const auto isReal = [](const GenericArguments& arguments) {
            return !arguments.empty() && std::ranges::none_of(arguments, isAbstractArgument);
        };
        std::string name;
        if (currentType != nullptr && isReal(currentType->arguments)) {
            name = currentType->name;
        }
        if (currentArguments != nullptr && isReal(*currentArguments)) {
            const std::string_view function = body.function != nullptr ? body.function->name : "";
            name += (name.empty() ? "" : ".") + std::string(function) + argumentList(*currentArguments);
        }
        if (name.size() > 100) {
            name = name.substr(0, 100) + "...";
        }
        return name;
    }
    void unsupported(const Node* node, std::string_view what) {
        errorWithHint(rangeOf(node), std::format("{} not supported by the compiler yet", what),
                      "it is part of the language and is being built");
    }
    static std::string quoted(const Type* type) { return std::format("'{}'", toString(type)); }

    Expr* make(ExprKind kind, const Type* type, SourceRange range) {
        Expr* expr = program.arena.create<Expr>();
        expr->kind = kind;
        expr->type = type;
        expr->range = range;
        expr->inUnsafe = body.inUnsafe;
        return expr;
    }
    Expr* make(ExprKind kind, const Type* type, SourceRange range, Expr* a, Expr* b = nullptr) {
        Expr* expr = make(kind, type, range);
        expr->a = a;
        expr->b = b;
        return expr;
    }
    /// Stands for code that was already reported.
    Expr* errorExpr(SourceRange range) {
        const auto isAbstractHere = [this] {
            return (currentType != nullptr && currentType->isAbstract) ||
                   (currentArguments != nullptr && std::ranges::any_of(*currentArguments, isAbstractArgument));
        };
        if (isAbstractHere()) {
            ++unknownsFound; // It may have a type that is not known here.
        } else if (!module->diagnostics.hasErrors() && !set.hasErrors()) {
            // Never lets code through that the compiler did not understand.
            error(range, "this is a bug in the compiler: it cannot check this code");
        }
        return make(ExprKind::Error, types.error, range);
    }
    Expr* convert(Expr* value, Conversion conversion, const Type* type) {
        Expr* expr = make(ExprKind::Convert, type, value->range, value);
        expr->conversion = conversion;
        return expr;
    }
    Expr* integerExpr(APSInt value, const Type* type, SourceRange range) {
        Expr* expr = make(ExprKind::Integer, type, range);
        expr->integer = &program.integers.emplace_back(std::move(value));
        return expr;
    }
    Expr* realExpr(APFloat value, const Type* type, SourceRange range) {
        Expr* expr = make(ExprKind::Float, type, range);
        expr->real = &program.reals.emplace_back(std::move(value));
        return expr;
    }
    Expr* booleanExpr(bool value, SourceRange range) {
        return integerExpr(APSInt(APInt(1, value), true), types.boolean, range);
    }
    Stmt* makeStmt(StmtKind kind, SourceRange range) {
        Stmt* stmt = program.arena.create<Stmt>();
        stmt->kind = kind;
        stmt->range = range;
        stmt->inUnsafe = body.inUnsafe;
        return stmt;
    }

    // ------------------------------------------------------------ names for editors

    /// Where a name is declared in the file of a module. The name must be a part of its text.
    static SourceRange placeOf(std::string_view name, const Module* where) {
        if (where == nullptr || where->file == nullptr || name.empty()) {
            return {};
        }
        const std::string_view text = where->file->text();
        const std::less<> isBefore;
        if (isBefore(name.data(), text.data()) || !isBefore(name.data(), text.data() + text.size())) {
            return {};
        }
        const auto begin = static_cast<uint32_t>(name.data() - text.data());
        return {begin, begin + static_cast<uint32_t>(name.size())};
    }

    /// Notes what a name in the current module means.
    void noteUse(SourceRange range, Definition definition) {
        if (range.begin == range.end || (definition.range.begin == definition.range.end && definition.module != nullptr && !definition.module->isHeader)) {
            return;
        }
        noted->use(module, range, noted->define(std::move(definition)));
    }

    void noteLocal(SourceRange range, const Local& local) {
        if (noted != nullptr) {
            const bool isParameter = body.function != nullptr && std::ranges::contains(body.function->parameters, &local);
            noteUse(range, {.kind = isParameter ? NameKind::Parameter : NameKind::Local, .name = std::string(local.name),
                            .module = module, .range = local.range, .type = local.type, .isMutable = local.isMutable});
        }
    }

    Definition definitionOf(std::string_view name, const Symbol& symbol, Module* where) {
        Definition made{.kind = NameKind::Type, .name = std::string(name), .module = where, .range = symbol.range, .type = symbol.type};
        if (symbol.function != nullptr) {
            made.kind = NameKind::Function;
            made.function = symbol.function;
            made.type = symbol.function->type;
        } else if (symbol.global != nullptr || symbol.value != nullptr) {
            made.kind = NameKind::Global;
            made.type = symbol.global != nullptr ? symbol.global->type : symbol.value->type;
            made.isMutable = symbol.global != nullptr && symbol.global->isMutable;
        } else if (symbol.import != nullptr) {
            made.kind = NameKind::Module;
            const auto target = where->imports.find(symbol.import);
            made.target = target != where->imports.end() ? target->second : nullptr;
        } else if (symbol.generic != nullptr) {
            made.generics = symbol.generic->parameters;
        }
        return made;
    }
    void noteSymbol(const Name& name, const Symbol& symbol, Module* where) {
        if (noted != nullptr) {
            noteUse(rangeOf(name), definitionOf(name.text, symbol, where));
        }
    }

    void noteArgument(const Name& name, const GenericArgument& argument) {
        if (noted != nullptr) {
            noteUse(rangeOf(name), {.kind = argument.value != nullptr ? NameKind::ValueParameter : NameKind::TypeParameter, .name = std::string(name.text),
                                    .module = module, .range = placeOf(argument.name, module),
                                    .type = argument.value != nullptr ? argument.value->type : argument.type});
        }
    }

    static Definition definitionOf(const Function& method) {
        return {.kind = NameKind::Method, .name = std::string(method.name), .module = method.module,
                .range = placeOf(method.name, method.module), .type = method.type, .function = &method};
    }
    void noteMethod(const Name& name, const Function& method) {
        if (noted != nullptr) {
            noteUse(rangeOf(name), definitionOf(method));
        }
    }

    static Definition definitionOf(const Field& field, const TypeInfo& info) {
        return {.kind = NameKind::Field, .name = std::string(field.name), .module = info.module,
                .range = placeOf(field.name, info.module), .type = field.type};
    }
    void noteField(const Name& name, const Field& field, const TypeInfo& info) {
        if (noted != nullptr) {
            noteUse(rangeOf(name), definitionOf(field, info));
        }
    }

    static Definition definitionOf(const Variant& variant) {
        const Module* const where = variant.origin->enumeration->module;
        return {.kind = NameKind::Variant, .name = std::string(variant.name), .module = where,
                .range = placeOf(variant.name, where), .type = variant.origin};
    }
    void noteVariant(const Name& name, const Variant& variant) {
        if (noted != nullptr) {
            noteUse(rangeOf(name), definitionOf(variant));
        }
    }

    void noteBuiltin(const Name& name, NameKind kind, const Type* type) {
        if (noted != nullptr) {
            noteUse(rangeOf(name), {.kind = kind, .name = std::string(name.text), .type = type});
        }
    }

    /// Whether this name is the one that the editor wants suggestions for, and
    /// has not got any.
    bool isSuggested(const Name& name) const {
        return noted != nullptr && noted->suggestions.module == module && name && noted->suggestions.place == Suggestions::Place::Nowhere &&
               rangeOf(name).begin == noted->suggestions.offset;
    }

    /// Everything that has a name here.
    void suggestNames(Suggestions::Place place, const Type* wanted) {
        Suggestions& suggestions = noted->suggestions;
        suggestions.place = place;
        suggestions.wanted = wanted;
        std::set<std::string_view> seen;
        for (size_t i = body.locals.size(); i-- > 0;) {
            const Local& local = *body.locals[i];
            if (local.range.begin != local.range.end && seen.insert(local.name).second) {
                suggestions.items.push_back({.kind = NameKind::Local, .name = std::string(local.name), .module = module,
                                             .range = local.range, .type = local.type, .isMutable = local.isMutable});
            }
        }
        const auto addArguments = [&](const GenericArguments& arguments) {
            for (const GenericArgument& argument : arguments) {
                suggestions.items.push_back({.kind = argument.value != nullptr ? NameKind::ValueParameter : NameKind::TypeParameter,
                                             .name = std::string(argument.name), .module = module, .range = placeOf(argument.name, module),
                                             .type = argument.value != nullptr ? argument.value->type : argument.type});
            }
        };
        if (currentArguments != nullptr) {
            addArguments(*currentArguments);
        }
        if (currentType != nullptr) {
            addArguments(currentType->arguments);
            suggestions.items.push_back({.kind = NameKind::TypeParameter, .name = "Self", .type = currentType->type});
        }
        suggestSymbols(*module, false);
        suggestSymbols(set.core, true);
        if (module->projects != nullptr) {
            suggestSymbols(*module->projects, true);
        }
    }

    void suggestSymbols(Module& where, bool onlyPublic) {
        for (const auto& [name, symbol] : symbolsOf[&where]) {
            if (symbol.isPublic || !onlyPublic) {
                noted->suggestions.items.push_back(definitionOf(name, symbol, &where));
            }
        }
    }

    void suggestMethods(const TypeInfo& info, bool wantsSelf) {
        for (const auto& [name, method] : info.methods) {
            if (hasSelf(*method) == wantsSelf && (method->isPublic || info.module == module || method->isRequirement)) {
                noted->suggestions.items.push_back(definitionOf(*method));
            }
        }
    }
    void suggestVariants(const Type* type) {
        noted->suggestions.place = Suggestions::Place::Member;
        if (type != nullptr && type->is(TypeKind::Enum)) {
            resolveEnum(*type->enumeration);
            for (const Variant& variant : type->enumeration->variants) {
                noted->suggestions.items.push_back(definitionOf(variant));
            }
        }
    }
    void suggestFields(const StructInfo& info, Suggestions::Place place) {
        noted->suggestions.place = place;
        for (const Field& field : info.fields) {
            if (field.isPublic || info.module == module || info.isForeign) {
                noted->suggestions.items.push_back(definitionOf(field, info));
            }
        }
    }

    /// Suggests what may come after the dot.
    void suggestMembers(const MemberExpr& node) {
        Suggestions& suggestions = noted->suggestions;
        if (const ModulePath path = asModule(node.base); path.isModule) {
            suggestions.place = Suggestions::Place::Member;
            if (path.module != nullptr && path.module->isHeader) {
                suggestions.header = path.module;
            } else if (path.module != nullptr) {
                suggestSymbols(*path.module, true);
            }
            return;
        }
        if (const Type* named = asTypeName(node.base)) {
            suggestions.place = Suggestions::Place::Member;
            if (const TypeInfo* info = infoOf(named)) {
                suggestMethods(*info, false);
            }
            suggestVariants(named);
            return;
        }
        const Type* type = settle(checkValue(node.base, nullptr))->type;
        if (type->is(TypeKind::Pointer)) {
            type = type->element;
        }
        suggestions.place = Suggestions::Place::Member;
        if (type->is(TypeKind::Struct)) {
            resolveStruct(*type->structure);
            suggestFields(*type->structure, Suggestions::Place::Member);
        }
        if (const TypeInfo* info = infoOf(type)) {
            suggestMethods(*info, true);
        }
        const auto add = [&](std::string_view name, const Type* itsType) {
            suggestions.items.push_back({.kind = NameKind::Builtin, .name = std::string(name), .type = itsType});
        };
        if (type->isRow() || type->is(TypeKind::Slice)) {
            add("length", types.usize);
        }
        if (type->is(TypeKind::Slice)) {
            add("pointer", types.pointer(type->element, type->isMutable));
        }
        for (uint64_t i = 0; type->is(TypeKind::Vector) && i < std::min<uint64_t>(type->length, 4); ++i) {
            add(std::string_view("xyzw").substr(i, 1), type->element);
        }
    }

    // ------------------------------------------------------------ declarations

    void declare(const Name& name, Symbol symbol) {
        symbol.range = rangeOf(name);
        noteSymbol(name, symbol, module);
        if (types.find(name.text) != nullptr || name.text == "Self" || name.text == "vector" || name.text == "Type") {
            error(symbol.range, "'{}' is the name of a built-in type", name.text);
            return;
        }
        if (name.text == "_") {
            error(symbol.range, "'_' is not a name that can be declared");
            return;
        }
        if (isBuiltinFunction(name.text)) {
            error(symbol.range, "'{}' is the name of a built-in function", name.text);
            return;
        }
        const auto [found, isNew] = symbols().emplace(name.text, symbol);
        if (!isNew) {
            const uint32_t line = module->file->lineColumn(found->second.range.begin).line;
            error(symbol.range, "'{}' is already declared on line {}", name.text, line);
        }
    }

    static bool hasAttribute(const Modifiers& modifiers, std::string_view name) {
        return std::ranges::any_of(modifiers.attributes, [&](const Attribute& each) { return each.name.text == name; });
    }

    /// `known` has the attributes that mean something here.
    void checkModifiers(const Modifiers& modifiers, std::initializer_list<std::string_view> known = {}) {
        for (const Attribute& attribute : modifiers.attributes) {
            if (std::ranges::contains(known, attribute.name.text)) {
                constexpr std::array simple{"@escapes", "@packed", "@naked", "@trapHandler"};
                if (std::ranges::contains(simple, attribute.name.text) && !attribute.arguments.empty()) {
                    error(rangeOf(attribute.name), "'{}' takes no arguments", attribute.name.text);
                }
                continue;
            }
            constexpr std::array elsewhere{"@escapes", "@stepLimit", "@packed", "@align",
                                           "@section",  "@name",      "@naked",  "@trapHandler"};
            if (std::ranges::contains(elsewhere, attribute.name.text)) {
                error(rangeOf(attribute.name), "'{}' has no meaning here", attribute.name.text);
                continue;
            }
            error(rangeOf(attribute.name), "there is no attribute '{}'", attribute.name.text);
        }
    }

    /// The text after `extern`. No other language has its rules here.
    void checkLanguage(uint32_t token) {
        const SourceRange range = module->tree.source.tokens[token].range;
        if (const std::string_view text = module->file->text(range); text != "\"C\"") {
            error(range, "'extern' needs \"C\" here, and not {}", text);
        }
    }

    void declareItem(const Node* item, bool isExtern) {
        switch (item->kind) {
        case NodeKind::ErrorNode: break;
        case NodeKind::FunctionDecl: {
            const auto& declaration = *as<FunctionDecl>(item);
            if (declaration.externToken != 0) {
                checkLanguage(declaration.externToken);
            }
            Function* function = declareFunction(declaration, nullptr, isExtern);
            if (declaration.name) {
                declare(declaration.name, {.function = function, .isPublic = declaration.modifiers.isPublic});
            }
            break;
        }
        case NodeKind::StructDecl: {
            const auto& declaration = *as<StructDecl>(item);
            checkModifiers(declaration.modifiers, {"@packed", "@align"});
            declareType(item, declaration);
            break;
        }
        case NodeKind::EnumDecl: {
            const auto& declaration = *as<EnumDecl>(item);
            checkModifiers(declaration.modifiers);
            declareType(item, declaration);
            break;
        }
        case NodeKind::GlobalDecl: {
            const auto& declaration = *as<GlobalDecl>(item);
            checkModifiers(declaration.modifiers, {"@section", "@name"});
            Global& global = program.globals.emplace_back();
            global.name = declaration.name.text;
            global.isExtern = isExtern && declaration.value == nullptr;
            global.isExported = isExtern && declaration.value != nullptr;
            global.isPublic = declaration.modifiers.isPublic;
            global.linkName = isExtern ? std::string(global.name) : "";
            global.isMutable = declaration.isMutable;
            global.declaration = &declaration;
            global.module = module;
            if (declaration.name) {
                declare(declaration.name, {.global = &global, .isPublic = declaration.modifiers.isPublic});
            }
            break;
        }
        case NodeKind::AliasDecl: {
            const auto& declaration = *as<AliasDecl>(item);
            checkModifiers(declaration.modifiers);
            if (!declaration.generics.empty()) {
                declareTemplate(item, declaration);
                break;
            }
            if (declaration.name) {
                declare(declaration.name, {.alias = &declaration, .isPublic = declaration.modifiers.isPublic});
            }
            break;
        }
        case NodeKind::ExternBlock:
            checkLanguage(as<ExternBlock>(item)->language);
            for (const Node* member : as<ExternBlock>(item)->members) {
                declareItem(member, true);
            }
            break;
        case NodeKind::ImportDecl: {
            const auto& declaration = *as<ImportDecl>(item);
            if (!program.target.hasSystem() && !module->isLibrary && declaration.path.size() == 2 && declaration.path[0].text == "std" &&
                declaration.path[1].text != "atomics" && declaration.path[1].text != "vectors") {
                errorWithHint(rangeOf(declaration.path[1]), std::format("'std.{}' needs an operating system", declaration.path[1].text),
                              "'std.atomics' and 'std.vectors' do not");
            }
            const Name& name = declaration.alias ? declaration.alias : declaration.path.back();
            if (name) {
                declare(name, {.import = &declaration, .isPublic = declaration.modifiers.isPublic});
            }
            break;
        }
        case NodeKind::HeaderImportDecl: {
            const auto& declaration = *as<HeaderImportDecl>(item);
            if (declaration.alias) {
                declare(declaration.alias, {.import = item, .isPublic = declaration.modifiers.isPublic});
            }
            break;
        }
        case NodeKind::InterfaceDecl: {
            const auto& declaration = *as<InterfaceDecl>(item);
            checkModifiers(declaration.modifiers);
            declareType(item, declaration);
            break;
        }
        case NodeKind::TestDecl: declareTest(*as<TestDecl>(item)); break;
        default: blocks.emplace_back(module, as<ComptimeDecl>(item)->body); break;
        }
    }

    /// A test is a function that returns `!void`, and whose name is a text.
    void declareTest(const TestDecl& test) {
        const auto at = [&](auto* node) {
            node->firstToken = test.name;
            node->endToken = test.name + 1;
            return node;
        };
        auto* nothing = at(program.arena.create<NamedType>());
        nothing->path = program.arena.copy(std::vector<Name>{{"void", test.name}});
        auto* result = at(program.arena.create<ResultType>());
        result->value = nothing;
        std::string_view text = module->file->text(module->tree.source.tokens[test.name].range);
        text = text.size() < 2 ? text : text.substr(1, text.size() - 2);
        auto* declaration = program.arena.create<FunctionDecl>();
        declaration->firstToken = test.firstToken;
        declaration->endToken = test.endToken;
        declaration->name = {text, test.name};
        declaration->result = result;
        declaration->body = test.body;
        Function* function = declareFunction(*declaration, nullptr, false);
        function->isTest = true;
        // Those of other packages are the matter of their authors.
        if (module->package == nullptr || module->package->name.empty()) {
            program.tests.push_back(function);
        }
    }

    /// `expect(a == b)` tells the library what both sides are, if that is false.
    Expr* checkExpect(const CallExpr& node) {
        const SourceRange range = rangeOf(&node);
        if (module->testing == nullptr) {
            error(range, "'expect' is only for modules with tests");
            return errorExpr(range);
        }
        if (node.arguments.size() != 1) {
            errorWithHint(range, "'expect' takes one condition", "write it as in 'expect(count == 3)'");
            return errorExpr(range);
        }
        Expr* condition = checkCondition(node.arguments[0]);
        if (condition->kind == ExprKind::Error) {
            return condition;
        }
        Expr* left = nullptr;
        Expr* right = nullptr;
        if (condition->kind == ExprKind::Binary && isWritable(condition->a->type) && isWritable(condition->b->type)) {
            const auto keep = [&](Expr*& side) {
                side = temporary(side);
                Expr* again = make(ExprKind::Local, side->type, side->range);
                again->local = side->local;
                return again;
            };
            left = keep(condition->a);
            right = keep(condition->b);
        }
        const SourceRange code = rangeOf(node.arguments[0]);
        const auto [line, column] = module->file->lineColumn(range.begin);
        const auto text = [&](std::string value) { return textExpr(std::move(value), types.string, range); };
        Function* function = symbolsOf[module->testing].at("checkExpectation").function;
        resolveSignature(*function);
        Expr* call = make(ExprKind::Call, types.voidType, range, functionValue(*function, range, true));
        call->items = program.arena.copy(std::vector<Expr*>{
            condition, text(std::format("{}:{}:{}", module->file->path(), line, column)), text(std::string(module->file->text(code))),
            booleanExpr(left != nullptr, range), formatOf(left, range), formatOf(right, range)});
        return call;
    }

    /// A text with only this value in it, or an empty one for null.
    Expr* formatOf(Expr* value, SourceRange range) {
        Expr* part = value != nullptr ? formatPart(value, optionsExpr({})) : partExpr("Text", {textExpr("", types.string, range)}, range);
        const Type* partType = coreType("FormatPart");
        Expr* array = make(ExprKind::Array, types.array(partType, 1), range);
        array->items = program.arena.copy(std::vector<Expr*>{part});
        Expr* format = structExpr(coreType("Format"), {make(ExprKind::ArraySlice, types.slice(partType, false), range,
                                                            temporary(array))});
        format->range = range;
        return format;
    }

    // ------------------------------------------------------------ generic code

    // Generic code is checked twice. The first time its parameters stand for
    // themselves, so mistakes in it are found even if nobody uses it, and it can
    // use only what the interfaces of a parameter promise. Then it is checked
    // again for each set of real arguments, which gives the code that runs.

    /// Reads the interfaces that all modules know.
    void loadCore() {
        set.core.name = "core";
        set.core.isLibrary = true;
        const TargetNames& target = program.target;
        set.core.file = std::make_unique<SourceFile>(
            "core.cru", std::format("{}pub Target target = Target {{ operatingSystem = .{}, architecture = .{}, buildMode = .{}, isAndroid = {} }};\n", coreSource,
                                    target.operatingSystem, target.architecture, target.buildMode, target.isAndroid));
        parse(*set.core.file, set.core.diagnostics, set.core.tree);
        module = &set.core;
        for (const Node* node : set.core.tree.items) {
            declareItem(node, false);
        }
    }

    size_t declarationCount() const {
        return program.functions.size() + program.structs.size() + program.enums.size() +
               program.interfaces.size() + program.globals.size() + program.parameters.size();
    }

    static bool isAbstractArgument(const GenericArgument& argument) {
        return argument.isAbstract || (argument.type != nullptr && isAbstract(argument.type));
    }

    /// Whether a type depends on a parameter that is not filled in.
    static bool isAbstract(const Type* type) {
        if (type == nullptr) {
            return false;
        }
        switch (type->kind) {
        case TypeKind::Parameter: return true;
        case TypeKind::Struct: return type->structure->isAbstract;
        case TypeKind::Enum: return type->enumeration->isAbstract;
        case TypeKind::Interface: return type->info->isAbstract;
        case TypeKind::Array:
        case TypeKind::Vector: return type->length >= unknownLength || isAbstract(type->element);
        default:
            return isAbstract(type->element) || (type->failure != nullptr && isAbstract(type->failure)) ||
                   std::ranges::any_of(type->parameters, isAbstract);
        }
    }

    /// What a generic parameter stands for here, or null.
    const GenericArgument* findArgument(std::string_view name) const {
        const GenericArguments* const ofType = currentType != nullptr ? &currentType->arguments : nullptr;
        for (const GenericArguments* arguments : {currentArguments, ofType}) {
            if (arguments != nullptr) {
                const auto found = std::ranges::find(*arguments, name, &GenericArgument::name);
                if (found != arguments->end()) {
                    return &*found;
                }
            }
        }
        return nullptr;
    }

    static std::string toText(const GenericArgument& argument) {
        if (argument.type != nullptr) {
            return toString(argument.type);
        }
        if (argument.isAbstract) {
            return argument.name.empty() ? "?" : std::string(argument.name);
        }
        if (argument.value->kind != ExprKind::Integer) {
            return "?";
        }
        if (argument.value->type->is(TypeKind::Bool)) {
            return argument.value->integer->isZero() ? "false" : "true";
        }
        llvm::SmallString<40> digits;
        argument.value->integer->toString(digits, 10);
        return std::string(digits);
    }
    static std::string argumentList(const GenericArguments& arguments) {
        std::string text;
        for (const GenericArgument& argument : arguments) {
            text += (text.empty() ? "<" : ", ") + toText(argument);
        }
        return text + ">";
    }

    /// Tells sets of arguments apart. Types with the same name can differ.
    static std::string keyOf(const GenericArguments& arguments) {
        std::string key;
        for (const GenericArgument& argument : arguments) {
            key += argument.type != nullptr ? std::format("{};", static_cast<const void*>(argument.type))
                                            : argument.isAbstract         ? std::format("?{};", argument.value->index)
                                                                    : "=" + toText(argument) + ";";
        }
        return key;
    }

    /// Whether types are nested deeper than this, or have more parts than are left.
    static bool isLarge(const GenericArguments& arguments, int depth, int& parts) {
        return std::ranges::any_of(arguments, [&](const GenericArgument& argument) {
            return argument.type != nullptr && isLarge(argument.type, depth, parts);
        });
    }
    static bool isLarge(const Type* type, int depth, int& parts) {
        for (; type != nullptr; type = type->element, --depth) {
            if (depth <= 0 || --parts <= 0) {
                return true;
            }
            const TypeInfo* info = type->is(TypeKind::Struct) ? static_cast<const TypeInfo*>(type->structure)
                                   : type->is(TypeKind::Enum) ? type->enumeration
                                                              : type->info;
            if (info != nullptr && isLarge(info->arguments, depth - 1, parts)) {
                return true;
            }
            if (std::ranges::any_of(type->parameters, [&](const Type* parameter) {
                    return isLarge(parameter, depth - 1, parts);
                })) {
                return true;
            }
        }
        return false;
    }
    /// Stops generic code that needs itself with ever larger arguments. They can
    /// double each time, as in `T(T)`, and then only their size tells soon enough.
    bool isDeep(const GenericArguments& arguments, SourceRange range, std::string_view name) {
        int parts = 4096;
        if (!isLarge(arguments, 40, parts)) {
            return false;
        }
        error(range, "'{}' needs itself with ever larger arguments", name);
        return true;
    }

    template <typename Declaration>
    void declareTemplate(const Node* item, const Declaration& declaration) {
        Template& made = templates.emplace_back(Template{item, module, declaration.generics, {}, false});
        if (declaration.name) {
            declare(declaration.name, {.generic = &made, .isPublic = declaration.modifiers.isPublic});
        }
    }

    template <typename Declaration>
    void declareType(const Node* item, const Declaration& declaration) {
        if (!declaration.generics.empty()) {
            declareTemplate(item, declaration);
        } else if (const Type* type = makeType(item, {}, false); declaration.name) {
            declare(declaration.name, {.type = type, .isPublic = declaration.modifiers.isPublic});
        }
    }

    /// Creates a type from its declaration in the current module.
    const Type* makeType(const Node* node, const GenericArguments& arguments, bool isIdentity) {
        const auto prepare = [&](TypeInfo& info, std::string_view name) {
            info.name = arguments.empty() ? name
                                          : program.texts.emplace_back(std::string(name) + argumentList(arguments));
            info.module = module;
            info.origin = node;
            info.arguments = arguments;
            info.isAbstract = std::ranges::any_of(arguments, isAbstractArgument);
            info.isIdentity = isIdentity;
        };
        if (const auto* structure = as<StructDecl>(node)) {
            StructInfo& info = program.structs.emplace_back();
            prepare(info, structure->name.text);
            info.declaration = structure;
            info.isUnion = structure->isUnion;
            return info.type = types.structure(info.name, &info);
        }
        if (const auto* enumeration = as<EnumDecl>(node)) {
            EnumInfo& info = program.enums.emplace_back();
            prepare(info, enumeration->name.text);
            info.declaration = enumeration;
            return info.type = types.enumeration(info.name, &info);
        }
        InterfaceInfo& info = program.interfaces.emplace_back();
        prepare(info, as<InterfaceDecl>(node)->name.text);
        info.declaration = as<InterfaceDecl>(node);
        return info.type = types.interface(info.name, &info);
    }

    /// The type that a generic type or alias gives for some arguments.
    const Type* instantiate(Template& generic, List<Node*> nodes, SourceRange range) {
        GenericArguments arguments;
        const std::string_view name = nameOf(generic.node);
        if (nodes.empty()) {
            errorWithHint(range, std::format("'{}' needs type arguments", name),
                          std::format("write them, as in '{}<{}>'", name, parameterNames(generic.parameters)));
            return types.error;
        }
        if (!resolveArguments(generic.parameters, nodes, generic.module, nullptr, name, range, arguments) ||
            isDeep(arguments, range, name)) {
            return types.error;
        }
        return instantiate(generic, arguments, false);
    }
    const Type* instantiate(Template& generic, const GenericArguments& arguments, bool isIdentity) {
        const auto [found, isNew] = generic.instances.try_emplace(keyOf(arguments), types.error);
        if (!isNew) {
            return found->second;
        }
        const Visit visit(*this, generic.module, nullptr, &arguments);
        const auto* alias = as<AliasDecl>(generic.node);
        return found->second = alias != nullptr ? targetOf(*alias) : makeType(generic.node, arguments, isIdentity);
    }

    static std::string_view nameOf(const Node* node) {
        if (const auto* structure = as<StructDecl>(node)) {
            return structure->name.text;
        }
        if (const auto* enumeration = as<EnumDecl>(node)) {
            return enumeration->name.text;
        }
        const auto* alias = as<AliasDecl>(node);
        return alias != nullptr ? alias->name.text : as<InterfaceDecl>(node)->name.text;
    }
    static std::string parameterNames(List<GenericParameter> parameters) {
        std::string text;
        for (const GenericParameter& parameter : parameters) {
            text += (text.empty() ? "" : ", ") + std::string(parameter.name.text);
        }
        return text;
    }

    /// Resolves written arguments. They are code of the current module, and the
    /// parameters belong to `owner`, or to a declaration in `home`.
    bool resolveArguments(List<GenericParameter> parameters, List<Node*> nodes, Module* home, TypeInfo* owner,
                          std::string_view name, SourceRange range, GenericArguments& arguments) {
        if (nodes.size() != parameters.size()) {
            error(range, "'{}' takes {} type argument{}, and {} are given", name, parameters.size(),
                  parameters.size() == 1 ? "" : "s", nodes.size());
            return false;
        }
        for (size_t i = 0; i < parameters.size(); ++i) {
            if (!resolveArgument(parameters[i], nodes[i], home, owner, arguments)) {
                return false;
            }
        }
        return checkBounds(parameters, arguments, home, owner, range);
    }

    bool resolveArgument(const GenericParameter& parameter, const Node* node, Module* home, TypeInfo* owner,
                         GenericArguments& arguments) {
        GenericArgument argument{.name = parameter.name.text};
        if (parameter.type == nullptr) {
            argument.type = resolveValueType(node, "a type argument is");
            if (argument.type->isError()) {
                return false;
            }
        } else {
            const Type* type = valueParameterType(parameter, home, owner, arguments);
            if (type->isError()) {
                return false;
            }
            const Node* value = node;
            if (const auto* named = as<NamedType>(node)) {
                value = asExpression(*named); // Written like a type, but this is the name of a value.
            }
            argument.value = checkConstant(value, type, "a generic argument");
            if (argument.value->kind == ExprKind::Error) {
                return false;
            }
            argument.isAbstract = argument.value->kind == ExprKind::Unknown;
        }
        arguments.push_back(argument);
        return true;
    }

    const Type* valueParameterType(const GenericParameter& parameter, Module* home, TypeInfo* owner,
                                   const GenericArguments& arguments) {
        const Visit visit(*this, home, owner, &arguments);
        const Type* type = resolveValueType(parameter.type, "a generic parameter is");
        if (type->isError() || type->is(TypeKind::Integer) || type->is(TypeKind::Bool) ||
            type->is(TypeKind::Character)) {
            return type;
        }
        error(rangeOf(parameter.type), "a generic parameter can be an integer, a bool or a character, not {}",
              quoted(type));
        return types.error;
    }

    const Node* asExpression(const NamedType& named) {
        const Node* result = nullptr;
        for (const Name& name : named.path) {
            if (result == nullptr) {
                auto* first = program.arena.create<NameExpr>();
                first->name = name;
                first->firstToken = name.token;
                first->endToken = name.token + 1;
                result = first;
            } else {
                auto* member = program.arena.create<MemberExpr>();
                member->base = const_cast<Node*>(result);
                member->name = name;
                member->firstToken = named.firstToken;
                member->endToken = name.token + 1;
                result = member;
            }
        }
        return result;
    }

    /// Whether every type has the interfaces that its parameter asks for.
    bool checkBounds(List<GenericParameter> parameters, const GenericArguments& arguments, Module* home,
                     TypeInfo* owner, SourceRange range) {
        for (size_t i = 0; i < parameters.size(); ++i) {
            for (const Node* bound : parameters[i].bounds) {
                const Type* interface = nullptr;
                {
                    const Visit visit(*this, home, owner, &arguments);
                    interface = resolveBound(bound);
                }
                if (interface != nullptr && !implements(arguments[i].type, *interface->info)) {
                    errorWithHint(range, std::format("'{}' must be a type with '{}', and '{}' does not have it",
                                                     parameters[i].name.text, interface->name, toString(arguments[i].type)),
                                  arguments[i].type->is(TypeKind::Parameter)
                                      ? std::format("write '{} : {}'", arguments[i].type->name, interface->name)
                                      : "");
                    return false;
                }
            }
        }
        return true;
    }

    /// An interface after ':'. Null after an error.
    const Type* resolveBound(const Node* node) {
        const Type* type = resolveType(node);
        if (type->is(TypeKind::Interface)) {
            return type;
        }
        if (!type->isError()) {
            error(rangeOf(node), "{} is not an interface", quoted(type));
        }
        return nullptr;
    }

    /// Arguments that stand for any others.
    GenericArguments abstractArguments(List<GenericParameter> parameters, TypeInfo* owner) {
        GenericArguments arguments;
        for (const GenericParameter& parameter : parameters) {
            std::string_view name = parameter.name.text;
            if (types.find(name) != nullptr || isBuiltinFunction(name) || name == "Self" || name == "_") {
                error(rangeOf(parameter.name), "'{}' is a built-in name", name);
                name = {}; // The name keeps its other meaning.
            } else if (symbols().contains(name)) {
                error(rangeOf(parameter.name), "'{}' is already the name of something in this module", name);
            } else if (std::ranges::contains(arguments, name, &GenericArgument::name) ||
                       (owner != nullptr && std::ranges::contains(owner->arguments, name, &GenericArgument::name))) {
                error(rangeOf(parameter.name), "there are two generic parameters named '{}'", name);
            }
            GenericArgument argument{.name = name, .isAbstract = true};
            if (parameter.type == nullptr) {
                ParameterInfo& info = program.parameters.emplace_back();
                info.name = name;
                info.module = module;
                info.declaration = &parameter;
                info.isAbstract = true;
                info.type = argument.type = types.parameter(name, &info);
            } else {
                const Type* type = valueParameterType(parameter, module, owner, arguments);
                argument.value = make(ExprKind::Unknown, type, rangeOf(parameter.name));
                argument.value->index = ++unknownValues;
            }
            arguments.push_back(argument);
            noteArgument(parameter.name, argument);
        }
        return arguments;
    }

    /// Checks a generic type once with parameters that stand for themselves.
    void makeIdentity(Template& generic) {
        if (std::exchange(generic.hasIdentity, true)) {
            return;
        }
        const Visit visit(*this, generic.module, nullptr);
        const GenericArguments arguments = abstractArguments(generic.parameters, nullptr);
        giveScope(arguments, nullptr);
        instantiate(generic, arguments, true);
    }

    /// The bounds of one parameter may name the others.
    void giveScope(const GenericArguments& arguments, const TypeInfo* owner) {
        GenericArguments& scope = program.scopes.emplace_back(arguments);
        if (owner != nullptr) {
            scope.insert(scope.end(), owner->arguments.begin(), owner->arguments.end());
        }
        for (const GenericArgument& argument : arguments) {
            if (argument.type != nullptr) {
                static_cast<ParameterInfo&>(*argument.type->info).scope = &scope;
            }
        }
    }

    void makeIdentity(Function& generic) {
        const TypeInfo* owner = generic.owner;
        const bool isOther = owner != nullptr && !owner->arguments.empty() && !owner->isIdentity;
        if (!generic.isTemplate || generic.isRequirement || isOther || !withIdentity.insert(&generic).second) {
            return;
        }
        const Visit visit(*this, generic.module, generic.owner);
        const GenericArguments arguments = abstractArguments(generic.declaration->generics, generic.owner);
        giveScope(arguments, generic.owner);
        instantiate(generic, arguments)->isIdentity = true;
    }

    Function* instantiate(Function& generic, const GenericArguments& arguments) {
        Function*& made = functionInstances[&generic][keyOf(arguments)];
        if (made == nullptr) {
            const Visit visit(*this, generic.module, generic.owner);
            made = declareFunction(*generic.declaration, generic.owner, false);
            made->isExtern = false;
            made->isExported = generic.isExtern || generic.isExported;
            made->isTemplate = false;
            made->isAbstract |= std::ranges::any_of(arguments, isAbstractArgument);
            made->arguments = arguments;
            made->linkName += argumentList(arguments);
        }
        return made;
    }

    /// The function for written arguments, or null after an error.
    Function* withArguments(Function& function, List<Node*> nodes, SourceRange range) {
        if (nodes.empty() && !function.isTemplate) {
            return &function;
        }
        const List<GenericParameter> parameters = function.isTemplate ? function.declaration->generics
                                                                       : List<GenericParameter>();
        if (nodes.empty()) {
            errorWithHint(range, std::format("'{}' needs type arguments here", function.name),
                          std::format("write them, as in '{}<{}>'", function.name, parameterNames(parameters)));
            return nullptr;
        }
        if (parameters.empty()) {
            error(range, "'{}' takes no type arguments", function.name);
            return nullptr;
        }
        GenericArguments arguments;
        if (!resolveArguments(parameters, nodes, function.module, function.owner, function.name, range, arguments) ||
            isDeep(arguments, range, function.name)) {
            return nullptr;
        }
        return instantiate(function, arguments);
    }

    /// The generic function that is called by name, or null.
    Function* templateOf(const Node* callee) {
        Function* function = nullptr;
        if (const auto* name = as<NameExpr>(callee)) {
            const std::string_view wanted = name->name.text;
            const auto found = symbols().find(wanted);
            const Symbol* symbol = found != symbols().end() ? &found->second : coreSymbol(wanted);
            if (symbol != nullptr && findLocal(wanted) == nullptr) {
                noteSymbol(name->name, *symbol, found != symbols().end() ? module : coreModuleOf(wanted));
                function = symbol->function;
            }
        } else if (const auto* member = as<MemberExpr>(callee)) {
            if (const Outside outside = asOutside(callee); outside.isOutside) {
                function = outside.symbol != nullptr ? outside.symbol->function : nullptr;
            } else if (const Type* type = asTypeName(member->base); type != nullptr) {
                if (const TypeInfo* info = infoOf(type)) {
                    const auto found = info->methods.find(member->name.text);
                    function = found != info->methods.end() ? found->second : nullptr;
                    if (function != nullptr) {
                        noteMethod(member->name, *function);
                    }
                }
            }
        }
        return function != nullptr && function->isTemplate ? function : nullptr;
    }

    /// Works out the arguments of a generic function from a call. `ready` gets
    /// the values of the arguments that were checked for that. Returns null
    /// after an error.
    Function* inferArguments(Function& generic, const CallExpr& node, List<Node*> written, const Expr* self,
                             const Type* wanted, std::vector<Expr*>& ready) {
        const SourceRange range = rangeOf(&node);
        const FunctionDecl& declaration = *generic.declaration;
        const List<GenericParameter> parameters = declaration.generics;
        if (written.size() > parameters.size()) {
            withArguments(generic, written, range); // Reports it.
            return nullptr;
        }
        GenericArguments arguments;
        for (size_t i = 0; i < written.size(); ++i) {
            if (!resolveArgument(parameters[i], written[i], generic.module, generic.owner, arguments)) {
                return nullptr;
            }
        }
        for (size_t i = written.size(); i < parameters.size(); ++i) {
            arguments.push_back({.name = parameters[i].name.text});
        }
        const auto isKnown = [&] {
            return std::ranges::none_of(arguments, [](const GenericArgument& argument) {
                return argument.type == nullptr && argument.value == nullptr;
            });
        };
        const size_t skipped = self != nullptr ? 1 : 0;
        ready.assign(node.arguments.size(), nullptr);
        if (!isKnown()) {
            const auto patternOf = [&](size_t i) -> const Node* {
                return i + skipped < declaration.parameters.size() ? declaration.parameters[i + skipped].type : nullptr;
            };
            const auto learn = [&](const Node* pattern, const Type* actual) {
                const Visit visit(*this, generic.module, generic.owner);
                unify(pattern, actual, arguments);
            };
            for (size_t i = 0; i < ready.size(); ++i) {
                if (!needsType(node.arguments[i])) {
                    ready[i] = checkValue(node.arguments[i], nullptr);
                    if (ready[i]->kind == ExprKind::Error) {
                        return nullptr;
                    }
                    if (!ready[i]->isUntyped && ready[i]->kind != ExprKind::Null && patternOf(i) != nullptr) {
                        const bool isList = ready[i]->kind == ExprKind::Array || ready[i]->kind == ExprKind::Fill;
                        const auto* slice = as<SliceType>(patternOf(i));
                        isList && slice != nullptr ? learn(slice->element, ready[i]->type->element)
                                                   : learn(patternOf(i), ready[i]->type);
                    }
                }
            }
            learnFromBounds(generic, arguments);
            if (wanted != nullptr && !wanted->isError()) {
                const auto* named = as<NamedType>(declaration.result);
                const bool isWhole = named != nullptr && named->path.size() == 1 && named->arguments.empty();
                const Type* target = wanted;
                while (isWhole && (target->is(TypeKind::Optional) || target->is(TypeKind::Result))) {
                    target = target->element;
                }
                const GenericArguments before = arguments;
                learn(declaration.result, target);
                // The wanted type is a guess, which literals can prove wrong.
                for (size_t i = 0; i < ready.size(); ++i) {
                    const auto* pattern = as<NamedType>(patternOf(i));
                    if (ready[i] == nullptr || !ready[i]->isUntyped || pattern == nullptr || pattern->path.size() != 1) {
                        continue;
                    }
                    const auto found = std::ranges::find(arguments, pattern->path[0].text, &GenericArgument::name);
                    if (found != arguments.end() && found->type != nullptr &&
                        tryCoerce(program.arena.create<Expr>(*ready[i]), found->type) == nullptr) {
                        arguments = before;
                    }
                }
            }
            for (size_t i = 0; i < ready.size(); ++i) {
                if (ready[i] != nullptr && ready[i]->isUntyped && patternOf(i) != nullptr) {
                    const Expr* settled = settle(program.arena.create<Expr>(*ready[i]));
                    if (settled->kind != ExprKind::Error) {
                        learn(patternOf(i), settled->type);
                    }
                }
            }
        }
        for (size_t i = 0; i < arguments.size(); ++i) {
            if (arguments[i].type == nullptr && arguments[i].value == nullptr) {
                errorWithHint(range, std::format("cannot tell what '{}' of '{}' is", arguments[i].name, generic.name),
                              std::format("write it, as in '{}<{}>(...)'", generic.name, parameterNames(parameters)));
                return nullptr;
            }
        }
        if (!checkBounds(parameters, arguments, generic.module, generic.owner, range) ||
            isDeep(arguments, range, generic.name)) {
            return nullptr;
        }
        return instantiate(generic, arguments);
    }

    /// A type that has `Maker<int32>` tells what `R` is in `M : Maker<R>`.
    void learnFromBounds(const Function& generic, GenericArguments& arguments) {
        const List<GenericParameter> parameters = generic.declaration->generics;
        const Visit visit(*this, generic.module, generic.owner);
        for (size_t i = 0; i < parameters.size(); ++i) {
            const Type* type = arguments[i].type;
            TypeInfo* info = type == nullptr                ? nullptr
                             : type->is(TypeKind::Struct) ? static_cast<TypeInfo*>(type->structure)
                             : type->is(TypeKind::Enum)   ? type->enumeration
                                                          : type->info;
            if (info == nullptr) {
                continue;
            }
            resolveBases(*info);
            for (const Node* bound : parameters[i].bounds) {
                for (const TypeInfo* interface : info->interfaces) {
                    unify(bound, interface->type, arguments);
                }
            }
        }
    }

    /// Fills in arguments so that the type written as `pattern` becomes
    /// `actual`. What does not fit is reported later, when the call is checked.
    void unify(const Node* pattern, const Type* actual, GenericArguments& arguments) {
        if (pattern == nullptr || actual->isError()) {
            return;
        }
        if (const auto* named = as<NamedType>(pattern)) {
            if (named->path.size() == 1 && named->arguments.empty()) {
                const auto found = std::ranges::find(arguments, named->path[0].text, &GenericArgument::name);
                const bool isValue = actual->is(TypeKind::Void) || actual->is(TypeKind::Never);
                if (found != arguments.end() && found->type == nullptr && found->value == nullptr && !isValue) {
                    found->type = actual;
                }
                return;
            }
            const TypeInfo* info = actual->is(TypeKind::Struct) ? static_cast<const TypeInfo*>(actual->structure)
                                   : actual->is(TypeKind::Enum) ? actual->enumeration
                                                                : actual->info;
            if (actual->is(TypeKind::Vector) && named->path.size() == 1 && named->path[0].text == "vector" && named->arguments.size() == 2) {
                unify(named->arguments[0], actual->element, arguments);
                unifyLength(named->arguments[1], actual, arguments);
                return;
            }
            const Template* generic = findTemplate(*named);
            if (generic == nullptr || info == nullptr || info->origin != generic->node ||
                info->arguments.size() != named->arguments.size()) {
                return;
            }
            for (size_t i = 0; i < named->arguments.size(); ++i) {
                const GenericArgument& known = info->arguments[i];
                if (known.type != nullptr) {
                    unify(named->arguments[i], known.type, arguments);
                } else {
                    unifyValue(named->arguments[i], known, arguments);
                }
            }
            return;
        }
        if (const auto* pointer = as<PointerType>(pattern)) {
            if (actual->is(TypeKind::Pointer) || actual->is(TypeKind::InterfacePointer)) {
                unify(pointer->target, actual->element, arguments);
            }
        } else if (const auto* slice = as<SliceType>(pattern)) {
            if (actual->is(TypeKind::Slice)) {
                unify(slice->element, actual->element, arguments);
            } else if (actual->is(TypeKind::Pointer) && actual->element->is(TypeKind::Array)) {
                // Not the right type, but then the error can say what to write.
                unify(slice->element, actual->element->element, arguments);
            }
        } else if (const auto* array = as<ArrayType>(pattern)) {
            if (actual->is(TypeKind::Array)) {
                unify(array->element, actual->element, arguments);
                unifyLength(array->length, actual, arguments);
            }
        } else if (const auto* optional = as<OptionalType>(pattern)) {
            unify(optional->value, actual->is(TypeKind::Optional) ? actual->element : actual, arguments);
        } else if (const auto* result = as<ResultType>(pattern)) {
            const bool isResult = actual->is(TypeKind::Result);
            unify(result->value, isResult ? actual->element : actual, arguments);
            if (isResult) {
                unify(result->error, actual->failure, arguments);
            }
        } else if (const auto* function = as<FunctionType>(pattern)) {
            const bool isGood = actual->is(TypeKind::Function) || (function->isCapturing && actual->is(TypeKind::Capturing));
            if (isGood && actual->parameters.size() == function->parameters.size()) {
                unify(function->result, actual->element, arguments);
                for (size_t i = 0; i < function->parameters.size(); ++i) {
                    unify(function->parameters[i], actual->parameters[i], arguments);
                }
            }
        }
    }

    void unifyLength(const Node* pattern, const Type* actual, GenericArguments& arguments) {
        Expr* length = lengthOf(actual, {});
        unifyValue(pattern, {.name = {}, .value = length, .isAbstract = length->kind == ExprKind::Unknown}, arguments);
    }

    static void unifyValue(const Node* pattern, const GenericArgument& known, GenericArguments& arguments) {
        std::string_view name;
        if (const auto* named = as<NamedType>(pattern); named != nullptr && named->path.size() == 1) {
            name = named->path[0].text;
        } else if (const auto* expression = as<NameExpr>(pattern)) {
            name = expression->name.text;
        }
        const auto found = std::ranges::find(arguments, name, &GenericArgument::name);
        if (!name.empty() && found != arguments.end() && found->type == nullptr && found->value == nullptr) {
            found->value = known.value;
            found->isAbstract = known.isAbstract;
        }
    }

    /// The generic type that a name in the current module stands for, or null.
    const Template* findTemplate(const NamedType& named) {
        Module* where = module;
        for (size_t i = 0; i < named.path.size(); ++i) {
            Symbols& names = symbolsOf[where];
            const auto found = names.find(named.path[i].text);
            if (found == names.end()) {
                return nullptr;
            }
            if (i + 1 == named.path.size()) {
                return found->second.generic;
            }
            const auto next = where->imports.find(found->second.import);
            if (next == where->imports.end() || next->second == nullptr) {
                return nullptr;
            }
            where = next->second;
        }
        return nullptr;
    }

    // ------------------------------------------------------------ interfaces

    /// Finds out which interfaces a type declares, without looking at the rest
    /// of it.
    void resolveBases(TypeInfo& info) {
        if (info.bases != State::New) {
            return;
        }
        info.bases = State::Busy;
        List<Node*> nodes;
        const Visit visit(*this, info.module, &info);
        if (const auto* structure = as<StructDecl>(info.origin)) {
            nodes = structure->bases;
        } else if (const auto* enumeration = as<EnumDecl>(info.origin)) {
            nodes = enumeration->bases;
        } else if (const auto* interface = as<InterfaceDecl>(info.origin)) {
            nodes = interface->bases;
        }
        const GenericArguments* outer = nullptr;
        if (info.type->is(TypeKind::Parameter)) {
            nodes = static_cast<ParameterInfo&>(info).declaration->bounds;
            outer = std::exchange(currentArguments, static_cast<ParameterInfo&>(info).scope);
        }
        for (const Node* node : nodes) {
            const Type* type = resolveType(node);
            if (type->isError()) {
                continue;
            }
            if (!type->is(TypeKind::Interface)) {
                if (as<EnumDecl>(info.origin) == nullptr) { // resolveEnum() reports those.
                    error(rangeOf(node), "{} is not an interface", quoted(type));
                }
                continue;
            }
            resolveBases(*type->info);
            if (type->info->bases == State::Busy) {
                error(rangeOf(node), "the interface '{}' includes itself", type->name);
                continue;
            }
            for (TypeInfo* inherited : type->info->interfaces) {
                if (!std::ranges::contains(info.interfaces, inherited)) {
                    info.interfaces.push_back(inherited);
                }
            }
            if (!std::ranges::contains(info.interfaces, type->info)) {
                info.interfaces.push_back(type->info);
            }
        }
        if (info.type->is(TypeKind::Parameter)) {
            currentArguments = outer;
        }
        info.bases = State::Done;
    }

    bool isCore(const TypeInfo& interface, std::string_view name) const {
        return interface.module == &set.core && interface.name == name;
    }
    bool hasInterface(TypeInfo& info, std::string_view name) {
        resolveBases(info);
        return std::ranges::any_of(info.interfaces, [&](const TypeInfo* one) { return isCore(*one, name); });
    }

    static bool isOrdered(const Type* type) { return type->isNumber() || type->is(TypeKind::Character); }

    // A parameter of generic code counts as a number if it says so.
    bool isNumeric(const Type* type) {
        return type->isNumber() || (type->is(TypeKind::Parameter) && hasInterface(*type->info, "Number"));
    }
    bool isIntegral(const Type* type) {
        return type->is(TypeKind::Integer) || (type->is(TypeKind::Parameter) && hasInterface(*type->info, "Integer"));
    }
    bool isReal(const Type* type) {
        return type->is(TypeKind::Float) || (type->is(TypeKind::Parameter) && hasInterface(*type->info, "Real"));
    }

    bool implements(const Type* type, const TypeInfo& interface) {
        if (type->isError()) {
            return true;
        }
        if (isCore(interface, "Copyable")) {
            return isCopyable(type);
        }
        if (isCore(interface, "Equatable")) {
            return isComparable(type);
        }
        if ((isCore(interface, "Number") && type->isNumber()) || (isCore(interface, "Integer") && type->is(TypeKind::Integer)) ||
            (isCore(interface, "Real") && type->is(TypeKind::Float))) {
            return true;
        }
        if ((isCore(interface, "Ordered") && isOrdered(type)) || (isCore(interface, "Formattable") && isWritable(type))) {
            return true;
        }
        return declares(type, interface);
    }

    /// Whether a pointer to a value of the type can become one to the interface.
    bool hasMethodsOf(const Type* type, const TypeInfo& interface) {
        return isCore(interface, "Copyable") || isCore(interface, "Equatable") ? infoOf(type) != nullptr && implements(type, interface)
                                                                               : declares(type, interface);
    }

    /// Whether the declaration of the type names the interface.
    bool declares(const Type* type, const TypeInfo& interface) {
        TypeInfo* info = type->is(TypeKind::Struct) ? static_cast<TypeInfo*>(type->structure)
                         : type->is(TypeKind::Enum) ? type->enumeration
                                                    : type->info;
        if (info == nullptr || type->is(TypeKind::Interface)) {
            return false;
        }
        resolveBases(*info);
        return std::ranges::contains(info->interfaces, &interface);
    }

    /// Whether a value may exist twice. That is not known of a parameter that
    /// does not say so.
    bool isCopyable(const Type* type) {
        std::set<const Type*> visited;
        return isCopyable(type, visited);
    }
    bool isCopyable(const Type* type, std::set<const Type*>& visited) {
        const auto areCopyable = [&](const auto& all) {
            return std::ranges::all_of(all, [&](const Type* one) { return isCopyable(one, visited); });
        };
        switch (type->kind) {
        case TypeKind::Parameter: return hasInterface(*type->info, "Copyable");
        case TypeKind::Array:
        case TypeKind::Optional: return isCopyable(type->element, visited);
        case TypeKind::Result: return isCopyable(type->element, visited) && isCopyable(type->failure, visited);
        case TypeKind::Struct:
            if (isMarked(type->structure->declaration)) {
                return false;
            }
            if (type->structure->isForeign || !visited.insert(type).second) {
                return true;
            }
            resolveStruct(*type->structure);
            return std::ranges::all_of(type->structure->fields,
                                       [&](const Field& field) { return isCopyable(field.type, visited); });
        case TypeKind::Enum:
            if (isMarked(type->enumeration->declaration)) {
                return false;
            }
            if (!visited.insert(type).second) {
                return true;
            }
            resolveEnum(*type->enumeration);
            return std::ranges::all_of(type->enumeration->variants,
                                       [&](const Variant& variant) { return areCopyable(variant.payload); });
        default: return true;
        }
    }

    /// The same, and remembers the answer. The type must be complete.
    bool isUnlimited(const Type* type) {
        const auto [known, isNew] = copyable.try_emplace(type, true);
        if (isNew) {
            known->second = isCopyable(type);
        }
        return known->second;
    }

    template <typename Declaration>
    static bool isMarked(const Declaration* declaration) {
        return declaration != nullptr && declaration->isResource;
    }

    /// A type that holds a resource must say so. A generic one is a resource
    /// when its arguments make it one.
    void checkResource(const TypeInfo& info, const Type* part, SourceRange range) {
        if (info.arguments.empty() && !isMarked(as<StructDecl>(info.origin)) && !isMarked(as<EnumDecl>(info.origin)) &&
            !isCopyable(part)) {
            errorWithHint(range, std::format("'{}' holds a resource, so it is one too", info.name),
                          std::format("write 'resource' before the declaration of '{}'", info.name));
        }
    }

    /// The methods that an interface asks of `owner`, so with `Self` as that type.
    std::vector<Function*> requirementsOf(InterfaceInfo& interface, TypeInfo& owner) {
        std::vector<Function*> result;
        const Visit visit(*this, interface.module, &owner);
        for (const Node* member : interface.declaration->members) {
            const auto* declaration = as<FunctionDecl>(member);
            if (declaration == nullptr || !declaration->name) {
                continue;
            }
            Function* function = declareFunction(*declaration, &owner, false);
            function->isRequirement = true;
            function->isPublic = true;
            function->isAbstract = true;
            function->arguments = interface.arguments;
            noteMethod(declaration->name, *function);
            result.push_back(function);
        }
        return result;
    }

    void resolveInterface(InterfaceInfo& info) {
        if (info.state != State::New) {
            return;
        }
        info.state = State::Busy;
        resolveBases(info);
        const Visit visit(*this, info.module, &info);
        for (TypeInfo* base : info.interfaces) {
            addRequirements(static_cast<InterfaceInfo&>(*base), info, &info.slots);
        }
        addRequirements(info, info, &info.slots);
        for (const Function* function : info.slots) {
            if (!function->declaration->generics.empty()) {
                error(rangeOf(function->declaration->name), "a method of an interface cannot be generic");
            }
        }
        info.state = State::Done;
    }

    void resolveParameter(ParameterInfo& info) {
        if (info.state != State::New) {
            return;
        }
        info.state = State::Busy;
        resolveBases(info);
        for (TypeInfo* base : info.interfaces) {
            addRequirements(static_cast<InterfaceInfo&>(*base), info, nullptr);
        }
        info.state = State::Done;
    }

    void addRequirements(InterfaceInfo& interface, TypeInfo& owner, std::vector<Function*>* slots) {
        for (Function* function : requirementsOf(interface, owner)) {
            if (!owner.methods.emplace(function->name, function).second && slots != nullptr) {
                const Visit visit(*this, interface.module, &interface);
                error(rangeOf(function->declaration->name), "'{}' already has a method '{}'", owner.name,
                      function->name);
            }
            if (slots != nullptr) {
                slots->push_back(function);
            }
        }
    }

    /// Reports the methods that a type lacks for the interfaces it declares.
    void checkConformance(TypeInfo& info) {
        const bool isOther = !info.arguments.empty() && !info.isIdentity;
        if (info.conformance != State::New || info.origin == nullptr || isOther) {
            return;
        }
        info.conformance = State::Busy;
        resolveBases(info);
        const Visit visit(*this, info.module, &info);
        const Name& name = as<StructDecl>(info.origin) != nullptr ? as<StructDecl>(info.origin)->name
                                                                  : as<EnumDecl>(info.origin)->name;
        for (TypeInfo* interface : info.interfaces) {
            for (Function* wanted : requirementsOf(static_cast<InterfaceInfo&>(*interface), info)) {
                resolveSignature(*wanted);
                const auto found = info.methods.find(wanted->name);
                if (found == info.methods.end()) {
                    errorWithHint(rangeOf(name), std::format("'{}' lacks the method '{}' of '{}'", info.name,
                                                             wanted->name, interface->name),
                                  describe(*wanted));
                    continue;
                }
                Function& method = *found->second;
                resolveSignature(method);
                if (noted != nullptr) {
                    noted->related.emplace_back(noted->define(definitionOf(method)), noted->define(definitionOf(*wanted)));
                }
                const SourceRange place = rangeOf(method.declaration->name);
                if (method.isTemplate) {
                    error(place, "'{}' of '{}' is not generic", method.name, interface->name);
                } else if (method.infersErrors) {
                    errorWithHint(place, std::format("'{}' must name its error type, because '{}' asks for it",
                                                     method.name, interface->name), describe(*wanted));
                } else if (method.type != nullptr && wanted->type != nullptr && !method.type->isError() &&
                           !wanted->type->isError() &&
                           (method.type != wanted->type || method.isUnsafe != wanted->isUnsafe ||
                            hasSelf(method) != hasSelf(*wanted) || !keepsScopes(method, *wanted))) {
                    errorWithHint(place, std::format("'{}' differs from what '{}' asks for", method.name, interface->name),
                                  describe(*wanted));
                }
            }
        }
        info.conformance = State::Done;
    }

    /// Whether a method promises at least as much about pointers as the
    /// interface, through which it can be called.
    static bool keepsScopes(const Function& method, const Function& wanted) {
        return (method.escapes || !wanted.escapes) &&
               std::ranges::equal(method.parameters, wanted.parameters, [](const Local* own, const Local* theirs) {
                   return !own->isEscaping || theirs->isEscaping;
               });
    }

    static bool hasSelf(const Function& function) {
        const List<Parameter> parameters = function.declaration->parameters;
        return !parameters.empty() && parameters[0].kind != Parameter::Kind::Normal;
    }

    /// The signature that a method must have, for a hint.
    static std::string describe(const Function& function) {
        if (function.type == nullptr || function.type->isError()) {
            return {};
        }
        std::string text = std::format("it must be '{}{}{} {}(", function.escapes ? "@escapes " : "", function.isUnsafe ? "unsafe " : "",
                                       toString(function.result), function.name);
        for (size_t i = 0; i < function.parameters.size(); ++i) {
            const Parameter::Kind kind = function.declaration->parameters[i].kind;
            text += i == 0 ? "" : ", ";
            text += function.parameters[i]->isEscaping ? "@escapes " : "";
            text += kind == Parameter::Kind::Self                 ? "self"
                    : kind == Parameter::Kind::SelfPointer        ? "*self"
                    : kind == Parameter::Kind::SelfMutablePointer ? "*var self"
                                                                  : std::format("{} {}", toString(function.parameters[i]->type),
                                                                                function.parameters[i]->name);
        }
        return text + ")'";
    }

    /// Why a method cannot be called when only the interface is known, or an
    /// empty text.
    static std::string_view whyStatic(const Function& function) {
        const FunctionDecl& declaration = *function.declaration;
        if (!hasSelf(function) || declaration.parameters[0].kind == Parameter::Kind::Self) {
            return "it does not take the value by pointer";
        }
        bool usesSelf = mentionsSelf(declaration.result);
        for (const Parameter& parameter : declaration.parameters) {
            usesSelf |= mentionsSelf(parameter.type);
        }
        return usesSelf ? "its signature has 'Self', and the type is not known here" : "";
    }
    static bool mentionsSelf(const Node* node) {
        if (node == nullptr) {
            return false;
        }
        const auto anyOf = [](List<Node*> nodes) { return std::ranges::any_of(nodes, mentionsSelf); };
        switch (node->kind) {
        case NodeKind::NamedType:
            return as<NamedType>(node)->path[0].text == "Self" || anyOf(as<NamedType>(node)->arguments);
        case NodeKind::PointerType: return mentionsSelf(as<PointerType>(node)->target);
        case NodeKind::SliceType: return mentionsSelf(as<SliceType>(node)->element);
        case NodeKind::ArrayType: return mentionsSelf(as<ArrayType>(node)->element);
        case NodeKind::OptionalType: return mentionsSelf(as<OptionalType>(node)->value);
        case NodeKind::ResultType:
            return mentionsSelf(as<ResultType>(node)->value) || mentionsSelf(as<ResultType>(node)->error);
        case NodeKind::FunctionType:
            return mentionsSelf(as<FunctionType>(node)->result) || anyOf(as<FunctionType>(node)->parameters);
        default: return false;
        }
    }

    const MethodTable* tableOf(const Type* type, const Type* interface) {
        TypeInfo* info = infoOf(type);
        auto& wanted = static_cast<InterfaceInfo&>(*interface->info);
        resolveInterface(wanted);
        MethodTable*& table = methodTables[{info, &wanted}];
        if (table == nullptr) {
            table = &program.tables.emplace_back();
            table->name = std::format("{}.{} as {}", info->module->name, info->name, wanted.name);
            for (const Function* slot : wanted.slots) {
                const auto found = info->methods.find(slot->name);
                const bool isCallable = found != info->methods.end() && whyStatic(*slot).empty();
                table->methods.push_back(isCallable ? found->second : nullptr);
                if (isCallable) {
                    markUsed(*found->second, {});
                }
            }
        }
        return table;
    }

    /// `pointer.method(...)` where only the interface of the value is known.
    Expr* checkMethodCall(const CallExpr& node, const MemberExpr& member, Expr* base, Function& method) {
        const SourceRange range = rangeOf(&node);
        const auto& interface = static_cast<const InterfaceInfo&>(*method.owner);
        if (base->type->is(TypeKind::Pointer)) {
            base = make(ExprKind::Dereference, base->type->element, base->range, base);
        }
        resolveSignature(method);
        if (method.type == nullptr || method.type->isError()) {
            return errorExpr(range);
        }
        if (const std::string_view reason = whyStatic(method); !reason.empty()) {
            errorWithHint(rangeOf(member.name), std::format("'{}' cannot be called through '{}': {}", method.name,
                                                            interface.name, reason),
                          std::format("use a generic function with a parameter 'T : {}'", interface.name));
            return errorExpr(range);
        }
        if (!member.arguments.empty()) {
            error(rangeOf(&member), "'{}' takes no type arguments", method.name);
            return errorExpr(range);
        }
        if (method.declaration->parameters[0].kind == Parameter::Kind::SelfMutablePointer && !base->type->isMutable) {
            error(base->range, "'{}' changes the value, and this pointer is read-only", method.name);
            return errorExpr(range);
        }
        if (method.isUnsafe && !body.inUnsafe) {
            errorWithHint(range, std::format("calling '{}' is unsafe", method.name), "write 'unsafe' before the call");
        }
        // The value itself goes in front, as a pointer whose type is lost.
        std::vector<const Type*> parameters(method.type->parameters.begin(), method.type->parameters.end());
        std::vector<Expr*> arguments;
        if (!checkArguments(node, method.type, &method, base, arguments)) {
            return errorExpr(range);
        }
        parameters[0] = types.pointer(types.voidType, true);
        Expr* target = make(ExprKind::CallMethod, types.function(method.type->element, parameters), range);
        target->index = static_cast<uint64_t>(std::ranges::find(interface.slots, &method) - interface.slots.begin());
        Expr* call = make(ExprKind::Call, method.type->element, range, target);
        call->items = program.arena.copy(arguments);
        return call;
    }

    /// `a.isLessThan(&b)` on a number or character, as `Ordered` has it.
    Expr* checkLessThan(const CallExpr& node, Expr* base, const Type* type) {
        const SourceRange range = rangeOf(&node);
        if (node.arguments.size() != 1) {
            error(range, "'isLessThan' takes one argument");
            return errorExpr(range);
        }
        const Type* pointer = types.pointer(type, false);
        Expr* other = coerce(checkValue(node.arguments[0], pointer), pointer);
        if (other->kind == ExprKind::Error) {
            return errorExpr(range);
        }
        if (base->type->is(TypeKind::Pointer)) {
            base = make(ExprKind::Dereference, type, base->range, base);
        }
        return binaryOperation(BinaryOperator::Less, base, make(ExprKind::Dereference, type, other->range, other), range);
    }

    Function* declareFunction(const FunctionDecl& declaration, TypeInfo* owner, bool isExtern) {
        checkModifiers(declaration.modifiers, {"@stepLimit", "@escapes", "@section", "@name", "@naked", "@trapHandler"});
        Function& function = program.functions.emplace_back();
        function.name = declaration.name.text;
        function.declaration = &declaration;
        function.owner = owner;
        function.module = module;
        function.file = module->file.get();
        function.isPublic = declaration.modifiers.isPublic;
        function.isTemplate = !declaration.generics.empty();
        function.isAbstract = owner != nullptr && owner->isAbstract;
        isExtern |= declaration.externToken != 0;
        function.isExtern = isExtern && declaration.body == nullptr;
        function.isExported = isExtern && declaration.body != nullptr;
        function.linkName = isExtern ? std::string(function.name)
                            : owner  ? std::format("{}.{}.{}", module->name, owner->name, function.name)
                                     : std::format("{}.{}", module->name, function.name);
        return &function;
    }

    // ------------------------------------------------------------ types

    const Type* resolveType(const Node* node) {
        switch (node->kind) {
        case NodeKind::NamedType: return resolveNamed(*as<NamedType>(node));
        case NodeKind::PointerType: {
            const auto& pointer = *as<PointerType>(node);
            const Type* target = resolveType(pointer.target);
            return target->is(TypeKind::Interface) ? types.interfacePointer(target, pointer.isMutable)
                                                   : types.pointer(target, pointer.isMutable);
        }
        case NodeKind::SliceType: {
            const auto& slice = *as<SliceType>(node);
            return types.slice(resolveValueType(slice.element, "a slice holds"), slice.isMutable);
        }
        case NodeKind::ArrayType: {
            const auto& array = *as<ArrayType>(node);
            const Type* element = resolveValueType(array.element, "an array holds");
            const std::optional<uint64_t> length = arrayLength(array.length);
            if (!length) {
                return types.error;
            }
            const Type* type = types.array(element, *length);
            if (!structsDone) {
                pendingArrays.push_back({type, rangeOf(node), module});
                return type;
            }
            return checkArraySize(type, rangeOf(node)) ? type : types.error;
        }
        case NodeKind::OptionalType:
            return types.optional(resolveValueType(as<OptionalType>(node)->value, "an optional holds"));
        case NodeKind::FunctionType: {
            const auto& function = *as<FunctionType>(node);
            const Type* result = resolveType(function.result);
            std::vector<const Type*> parameters;
            for (const Node* parameter : function.parameters) {
                parameters.push_back(resolveValueType(parameter, "a parameter is"));
            }
            return types.function(result, parameters, function.isCapturing);
        }
        case NodeKind::ResultType: {
            const auto& result = *as<ResultType>(node);
            const Type* value = resolveType(result.value);
            if (result.error == nullptr) {
                errorWithHint(rangeOf(node), "the error type must be named here",
                              "only a function with a body can leave it out");
                return types.error;
            }
            const Type* failure = resolveErrorType(result.error);
            return types.result(value, failure);
        }
        case NodeKind::ErrorNode: ++errorsFound; return types.error;
        default: error(rangeOf(node), "expected a type"); return types.error;
        }
    }

    const Type* resolveErrorType(const Node* node) {
        const Type* type = resolveType(node);
        if (!type->isError() && !type->is(TypeKind::Enum)) {
            error(rangeOf(node), "an error is an enum, not {}", quoted(type));
            return types.error;
        }
        return type;
    }

    /// Resolves a type that must have values, so not `void` or `never`.
    const Type* resolveValueType(const Node* node, std::string_view use) {
        const Type* type = resolveType(node);
        if (type->is(TypeKind::Void) || type->is(TypeKind::Never)) {
            error(rangeOf(node), "{} a value, and {} has none", use, quoted(type));
            return types.error;
        }
        if (type->is(TypeKind::Interface)) {
            errorWithHint(rangeOf(node), std::format("{} a value, and {} is an interface", use, quoted(type)),
                          std::format("use a pointer, as in '*{}'", type->name));
            return types.error;
        }
        if (isOpaque(type)) {
            errorWithHint(rangeOf(node), std::format("{} a value, but C hides what is in {}", use, quoted(type)),
                          std::format("use a pointer, as in '?*var {}'", type->name));
            return types.error;
        }
        return type;
    }

    static bool isOpaque(const Type* type) { return type->is(TypeKind::Struct) && type->structure->isOpaque; }

    const Type* targetOf(const AliasDecl& alias) {
        if (!alias.isComputed) {
            return resolveType(alias.target);
        }
        const Body outer = enterComptime();
        body.buildsType = true;
        Expr* value = checkValue(alias.target, types.typeType);
        body = outer;
        if (value->kind == ExprKind::Error) {
            return types.error;
        }
        if (!value->type->is(TypeKind::Type)) {
            errorWithHint(rangeOf(alias.target), std::format("this gives {}, and not a type", withArticle(value->type)),
                          "call a function that returns 'Type'");
            return types.error;
        }
        value = computeConstant(value, alias.target, "this type");
        if (value->kind == ExprKind::Type) {
            return value->made;
        }
        // If it depends on what stands for the parameters, code that uses it is
        // checked only when that is known.
        return types.error;
    }

    Expr* typeExpr(const Type* type, SourceRange range) {
        if (type->isError()) {
            return errorExpr(range);
        }
        if (type->is(TypeKind::Void) || type->is(TypeKind::Never) || type->is(TypeKind::Interface) || isOpaque(type)) {
            error(range, "{} has no values, so a function cannot give it as a type", quoted(type));
            return errorExpr(range);
        }
        Expr* expr = make(ExprKind::Type, types.typeType, range);
        expr->made = type;
        return expr;
    }

    /// `struct { ... }` as a value.
    Expr* checkStructType(const StructExpr& node) {
        const SourceRange range = rangeOf(&node);
        if (!body.buildsType || body.function == nullptr) {
            errorWithHint(range, "a struct without a name can only be the result of a function that returns 'Type'",
                          "declare it outside of the function, with a name");
            return errorExpr(range);
        }
        // It can name what the function around it was made for.
        GenericArguments arguments = body.function->arguments;
        if (const TypeInfo* owner = typeAround(*body.function)) {
            arguments.insert(arguments.end(), owner->arguments.begin(), owner->arguments.end());
        }
        auto* declaration = program.arena.create<StructDecl>();
        declaration->firstToken = node.firstToken;
        declaration->endToken = node.endToken;
        declaration->name = {body.function->declaration->name.text, node.firstToken};
        declaration->members = node.members;
        return typeExpr(makeType(declaration, arguments, body.function->isIdentity), range);
    }

    void resolveAlias(std::string_view name, Symbol& symbol) {
        if (symbol.alias == nullptr || symbol.type != nullptr) {
            return;
        }
        if (symbol.isBusy) {
            error(symbol.range, "the alias '{}' refers to itself", name);
            symbol.type = types.error;
            return;
        }
        symbol.isBusy = true;
        const Visit visit(*this, module, nullptr);
        const Type* target = targetOf(*symbol.alias);
        if (symbol.type == nullptr) {
            symbol.type = target;
        }
    }

    // ------------------------------------------------------------ other modules

    /// The module that an import in the current one stands for. Null if the
    /// import failed, which was reported then.
    Module* follow(Symbol& symbol) {
        symbol.isUsed = true;
        const auto found = module->imports.find(symbol.import);
        return found != module->imports.end() ? found->second : nullptr;
    }

    /// Finds a public name of another module, or reports that there is none.
    Symbol* findIn(Module& other, const Name& name) {
        Symbols& names = symbolsOf[&other];
        auto found = names.find(name.text);
        if (found == names.end() && other.isHeader) {
            // Headers have many names, so each is looked up when it is needed.
            if (std::optional<CSymbol> symbol = headers.find(other, name.text)) {
                found = names.emplace(name.text, Symbol{.function = symbol->function,
                                                        .global = symbol->global,
                                                        .type = symbol->type,
                                                        .value = symbol->value,
                                                        .problem = std::move(symbol->problem),
                                                        .isPublic = true}).first;
            } else {
                error(rangeOf(name), "the C header '{}' has no '{}'", other.name, name.text);
                return nullptr;
            }
        }
        if (found == names.end()) {
            error(rangeOf(name), "the module '{}' has no '{}'", other.name, name.text);
            return nullptr;
        }
        noteSymbol(name, found->second, &other);
        if (!found->second.isPublic) {
            errorWithHint(rangeOf(name), std::format("'{}' is private to the module '{}'", name.text, other.name),
                          "write 'pub' before its declaration");
            return nullptr;
        }
        return &found->second;
    }

    /// What an expression such as `user` or `app.user` says about modules.
    struct ModulePath {
        bool isModule = false;
        Module* module = nullptr; ///< Null after an error.
    };
    ModulePath asModule(const Node* node) {
        if (const auto* name = as<NameExpr>(node)) {
            const auto found = symbols().find(name->name.text);
            if (found == symbols().end() || found->second.import == nullptr) {
                return {};
            }
            noteSymbol(name->name, found->second, module);
            return {true, follow(found->second)};
        }
        const auto* member = as<MemberExpr>(node);
        if (member == nullptr) {
            return {};
        }
        const ModulePath base = asModule(member->base);
        if (base.module == nullptr || !member->name) {
            return base;
        }
        // Not every member of a module is a module, so nothing is reported.
        const auto found = symbolsOf[base.module].find(member->name.text);
        if (found == symbolsOf[base.module].end() || found->second.import == nullptr || !found->second.isPublic) {
            return {};
        }
        noteSymbol(member->name, found->second, base.module);
        const Visit visit(*this, base.module, nullptr);
        return {true, follow(found->second)};
    }

    /// Something that `node` names in another module.
    struct Outside {
        bool isOutside = false;   ///< Whether it names anything there.
        Symbol* symbol = nullptr; ///< Null after an error.
        Module* module = nullptr;
    };
    Outside asOutside(const Node* node) {
        const auto* member = as<MemberExpr>(node);
        const ModulePath path = member != nullptr ? asModule(member->base) : ModulePath{};
        if (!path.isModule) {
            return {};
        }
        if (path.module == nullptr || !member->name) {
            return {true, nullptr, nullptr};
        }
        return {true, findIn(*path.module, member->name), path.module};
    }

    const Type* typeOf(Symbol& symbol, const Name& name, Module* where, List<Node*> arguments = {}) {
        {
            const Visit visit(*this, where, nullptr);
            resolveAlias(name.text, symbol);
        }
        if (!symbol.problem.empty()) {
            error(rangeOf(name), "'{}' cannot be used: {}", name.text, symbol.problem);
            return types.error;
        }
        if (symbol.generic != nullptr) {
            return instantiate(*symbol.generic, arguments, rangeOf(name));
        }
        if (!arguments.empty()) {
            error(rangeOf(name), "'{}' takes no type arguments", name.text);
            return types.error;
        }
        if (symbol.type == nullptr) {
            error(rangeOf(name), "'{}' is not a type", name.text);
            return types.error;
        }
        return symbol.type;
    }

    /// `module.Type`
    const Type* resolvePath(const NamedType& named) {
        Module* where = module;
        for (size_t i = 0; i + 1 < named.path.size(); ++i) {
            const Name& name = named.path[i];
            if (i == 0 && isSuggested(name)) {
                suggestNames(Suggestions::Place::Type, nullptr);
            }
            Symbol* symbol = nullptr;
            if (i > 0) {
                symbol = findIn(*where, name);
            } else if (const auto found = symbols().find(name.text); found != symbols().end()) {
                symbol = &found->second;
                noteSymbol(name, *symbol, module);
            } else {
                error(rangeOf(name), "there is no module '{}' here", name.text);
            }
            if (symbol == nullptr) {
                return types.error;
            }
            if (symbol->import == nullptr) {
                error(rangeOf(name), "'{}' is not a module", name.text);
                return types.error;
            }
            {
                const Visit visit(*this, where, nullptr);
                where = follow(*symbol);
            }
            if (where == nullptr) {
                return types.error;
            }
            if (isSuggested(named.path[i + 1])) {
                noted->suggestions.place = Suggestions::Place::Type;
                if (where->isHeader) {
                    noted->suggestions.header = where;
                } else {
                    suggestSymbols(*where, true);
                }
            }
        }
        const Name& name = named.path.back();
        if (!name) {
            return types.error;
        }
        Symbol* symbol = findIn(*where, name);
        return symbol != nullptr ? typeOf(*symbol, name, where, named.arguments) : types.error;
    }

    /// Whether an interface of the type asks for this method, so everybody may call it.
    bool isPromised(const TypeInfo& info, std::string_view name) {
        auto& type = const_cast<TypeInfo&>(info);
        if (!type.methods.contains(name)) {
            return false;
        }
        resolveBases(type);
        return std::ranges::any_of(type.interfaces, [&](TypeInfo* interface) {
            return std::ranges::any_of(requirementsOf(static_cast<InterfaceInfo&>(*interface), type), [&](const Function* wanted) { return wanted->name == name; });
        });
    }

    /// Reports the use of a private field or method outside of its module.
    void checkAccess(bool isPublic, const TypeInfo& info, const Name& name) {
        if (info.type->is(TypeKind::Interface) || info.type->is(TypeKind::Parameter)) {
            return; // An interface is a promise, so all of it is public.
        }
        if (!isPublic && info.module != module && info.module != nullptr && !isPromised(info, name.text)) {
            errorWithHint(rangeOf(name), std::format("'{}' is private to the module '{}'", name.text, info.module->name),
                          "write 'pub' before its declaration");
        }
    }

    /// `vector<T, n>`
    const Type* resolveVector(const NamedType& named) {
        if (named.arguments.size() != 2) {
            errorWithHint(rangeOf(&named), "a vector needs a type and a length", "write them, as in 'vector<float32, 4>'");
            return types.error;
        }
        const Type* element = resolveValueType(named.arguments[0], "an element is");
        const auto* name = as<NamedType>(named.arguments[1]);
        const std::optional<uint64_t> length = arrayLength(name != nullptr ? asExpression(*name) : named.arguments[1]);
        if (element->isError() || !length) {
            return types.error;
        }
        if (!isNumeric(element) && !element->is(TypeKind::Bool)) {
            errorWithHint(rangeOf(named.arguments[0]), std::format("a vector holds numbers or bools, not {}", quoted(element)),
                          element->is(TypeKind::Parameter) ? "ask for ': Number'" : "use an array");
            return types.error;
        }
        if (*length == 0 || (*length > 256 && *length < unknownLength)) {
            error(rangeOf(named.arguments[1]), "a vector has 1 to 256 elements");
            return types.error;
        }
        return types.vector(element, *length);
    }

    const Type* resolveNamed(const NamedType& named) {
        const Name& name = named.path[0];
        if (!name) {
            return types.error;
        }
        if (named.path.size() == 1 && isSuggested(name)) {
            suggestNames(Suggestions::Place::Type, nullptr);
        }
        if (const Local* field = named.path.size() == 2 ? findFieldInfo(name.text) : nullptr) {
            if (named.path[1].text != "Type") {
                error(rangeOf(named.path[1]), "a field has no type '{}', only 'Type'", named.path[1].text);
                return types.error;
            }
            const auto [type, index] = describedField(field, rangeOf(&named));
            return type != nullptr ? type->structure->fields[index].type : types.error;
        }
        if (named.path.size() > 1) {
            return resolvePath(named);
        }
        if (name.text == "vector") {
            return resolveVector(named);
        }
        if (name.text == "Type") {
            errorWithHint(rangeOf(&named), "'Type' can only be the result of a function that builds a type",
                          "a type becomes known with 'type Name = comptime function();'");
            return types.error;
        }
        const bool hasArguments = !named.arguments.empty();
        const auto takesNone = [&] {
            error(rangeOf(&named), "'{}' takes no type arguments", name.text);
            return types.error;
        };
        if (name.text == "Self") {
            if (currentType == nullptr) {
                error(rangeOf(&named), "'Self' has a meaning only inside a type");
                return types.error;
            }
            noteBuiltin(name, NameKind::Type, currentType->type);
            return hasArguments ? takesNone() : currentType->type;
        }
        if (const GenericArgument* argument = findArgument(name.text)) {
            noteArgument(name, *argument);
            if (argument->type == nullptr) {
                error(rangeOf(&named), "'{}' is a value, and a type is needed here", name.text);
                return types.error;
            }
            return hasArguments ? takesNone() : argument->type;
        }
        if (const Type* builtin = types.find(name.text)) {
            if (hasArguments) {
                return takesNone();
            }
            if (builtin->is(TypeKind::Float) && builtin->bits == 128 && !program.hasFloat128) {
                error(rangeOf(&named), "'float128' is not supported on this system yet");
                return types.error;
            }
            noteBuiltin(name, NameKind::Type, builtin);
            return builtin;
        }
        auto found = symbols().find(name.text);
        if (found == symbols().end()) {
            if (Symbol* common = coreSymbol(name.text)) {
                noteSymbol(name, *common, coreModuleOf(name.text));
                return typeOf(*common, name, &set.core, named.arguments);
            }
            std::string hint = suggestType(name.text);
            errorWithHint(rangeOf(&named), std::format("there is no type '{}'", name.text), hint);
            return types.error;
        }
        Symbol& symbol = found->second;
        resolveAlias(name.text, symbol);
        noteSymbol(name, symbol, module);
        if (symbol.generic != nullptr) {
            return instantiate(*symbol.generic, named.arguments, rangeOf(&named));
        }
        if (symbol.type == nullptr) {
            error(rangeOf(&named), "'{}' is not a type", name.text);
            return types.error;
        }
        if (hasArguments) {
            return takesNone();
        }
        return symbol.type;
    }

    /// Helps people who come from C and similar languages.
    static std::string suggestType(std::string_view name) {
        constexpr std::pair<std::string_view, std::string_view> known[] = {
            {"int", "int32"},     {"long", "int64"},      {"short", "int16"},  {"char", "char8"},
            {"float", "float32"}, {"double", "float64"},  {"size_t", "usize"}, {"byte", "uint8"},
            {"unsigned", "uint32"}, {"boolean", "bool"},  {"let", "val"},      {"const", "val"},
            {"auto", "val"},      {"String", "string"},   {"u8", "uint8"},     {"i32", "int32"},
        };
        for (const auto& [theirs, ours] : known) {
            if (name == theirs) {
                return std::format("use '{}'", ours);
            }
        }
        return {};
    }

    /// Keeps every size and offset inside what LLVM and the target can count.
    bool checkArraySize(const Type* type, SourceRange range) {
        if (type->isError() || isAbstract(type) || layoutOf(type).size < largestArray) {
            return true;
        }
        error(range, "this array is too large");
        return false;
    }

    Expr* lengthOf(const Type* array, SourceRange range) {
        if (array->length < unknownLength) {
            return typedInteger(APSInt(APInt(64, array->length), true), types.usize, range);
        }
        Expr* length = make(ExprKind::Unknown, types.usize, range);
        length->index = array->length - unknownLength;
        return length;
    }

    std::optional<uint64_t> arrayLength(const Node* node) {
        Expr* value = checkConstant(node, types.usize, "the length of an array");
        if (value->kind == ExprKind::Unknown) {
            return unknownLength + value->index;
        }
        if (value->kind != ExprKind::Integer) {
            return std::nullopt;
        }
        if (value->integer->getActiveBits() > 47) {
            error(value->range, "this array is too large");
            return std::nullopt;
        }
        return value->integer->getZExtValue();
    }

    void declareMethod(const FunctionDecl& declaration, TypeInfo& info) {
        Function* function = declareFunction(declaration, &info, false);
        if (declaration.name) {
            noteMethod(declaration.name, *function);
        }
        if (declaration.name && !info.methods.emplace(declaration.name.text, function).second) {
            error(rangeOf(declaration.name), "'{}' already has a method '{}'", info.name,
                  declaration.name.text);
        }
    }

    /// What declares the methods of a type, or null if it has none.
    TypeInfo* infoOf(const Type* type) {
        if (type->is(TypeKind::Struct)) {
            resolveStruct(*type->structure);
            return type->structure;
        }
        if (type->is(TypeKind::Enum)) {
            resolveEnum(*type->enumeration);
            return type->enumeration;
        }
        if (type->is(TypeKind::Parameter)) {
            resolveParameter(static_cast<ParameterInfo&>(*type->info));
            return type->info;
        }
        if (type->is(TypeKind::InterfacePointer)) {
            resolveInterface(static_cast<InterfaceInfo&>(*type->element->info));
            return type->element->info;
        }
        return nullptr;
    }

    void resolveEnum(EnumInfo& info) {
        if (info.state != State::New) {
            return;
        }
        info.state = State::Busy;
        const Visit visit(*this, info.module, &info);
        const EnumDecl& declaration = *info.declaration;
        const Type* named = nullptr;
        for (const Node* base : declaration.bases) {
            const Type* type = resolveType(base);
            if (type->isError()) {
                named = types.int32; // Already reported.
            } else if (type->is(TypeKind::Interface)) {
                continue;
            } else if (!type->is(TypeKind::Integer) || named != nullptr) {
                error(rangeOf(base), "an enum can have one integer type, and interfaces");
            } else {
                named = type;
            }
        }
        std::vector<Variant> variants;
        std::vector<APSInt> values;
        for (const Node* member : declaration.members) {
            if (const auto* method = as<FunctionDecl>(member)) {
                declareMethod(*method, info);
            } else if (const auto* variant = as<VariantDecl>(member); variant != nullptr && variant->name) {
                declareVariant(*variant, info, named, variants, values);
            }
        }
        for (const Variant& variant : variants) {
            if (const auto method = info.methods.find(variant.name); method != info.methods.end()) {
                error(rangeOf(method->second->declaration->name), "'{}' already has a value with this name",
                      info.name);
            }
        }
        if (variants.empty()) {
            error(rangeOf(declaration.name), "'{}' needs at least one value", info.name);
        }
        if (info.hasPayload && named != nullptr) {
            error(rangeOf(declaration.bases[0]), "only an enum without data can have an integer type");
            named = nullptr;
        }
        finishEnum(info, variants, values, named);
    }

    void declareVariant(const VariantDecl& declaration, EnumInfo& info, const Type* named,
                        std::vector<Variant>& variants, std::vector<APSInt>& values) {
        Variant variant;
        variant.name = declaration.name.text;
        variant.origin = info.type;
        variant.originIndex = static_cast<uint32_t>(variants.size());
        noteVariant(declaration.name, variant);
        if (std::ranges::contains(variants, variant.name, &Variant::name)) {
            error(rangeOf(declaration.name), "'{}' already has a value '{}'", info.name, variant.name);
            return;
        }
        std::vector<const Type*> payload;
        for (const Parameter& parameter : declaration.payload) {
            if (parameter.kind != Parameter::Kind::Normal || parameter.defaultValue != nullptr) {
                error(rangeOf(declaration.name), "the data of '{}' can only have types and names", variant.name);
                continue;
            }
            const Type* type = resolveValueType(parameter.type, "data is");
            payload.push_back(isFinite(type, parameter.type) ? type : types.error);
            checkResource(info, payload.back(), rangeOf(declaration.name));
        }
        info.hasPayload |= !declaration.payload.empty();
        variant.payload = program.arena.copy(payload);
        APSInt value = values.empty() ? APSInt(APInt(literalBits, 0), false) : values.back();
        if (!values.empty()) {
            ++value;
        }
        if (declaration.value != nullptr) {
            Expr* given = checkConstant(declaration.value, named != nullptr ? named : types.int64,
                                        "the number of an enum value");
            if (given->kind == ExprKind::Integer) {
                value = widened(*given->integer);
            }
            if (!declaration.payload.empty()) {
                error(given->range, "a value with data cannot have a number");
            }
        }
        if (named != nullptr && !fits(value, named)) {
            error(rangeOf(declaration.name), "the number of '{}' does not fit in {}", variant.name, quoted(named));
        }
        if (std::ranges::contains(values, value)) {
            error(rangeOf(declaration.name), "another value of '{}' has the same number", info.name);
        }
        variants.push_back(variant);
        values.push_back(value);
    }

    /// Chooses how the variants are told apart in memory.
    void finishEnum(EnumInfo& info, std::vector<Variant>& variants, std::vector<APSInt>& values,
                    const Type* named) {
        if (info.hasPayload || values.size() != variants.size()) {
            values.clear();
            for (size_t i = 0; i < variants.size(); ++i) {
                values.emplace_back(APInt(literalBits, i), false);
            }
        }
        info.tag = named;
        if (named == nullptr) {
            for (const std::string_view name :
                 {"uint8", "int8", "uint16", "int16", "uint32", "int32", "uint64", "int64"}) {
                const Type* type = types.find(name);
                if (std::ranges::all_of(values, [&](const APSInt& value) { return fits(value, type); })) {
                    info.tag = type;
                    break;
                }
            }
        }
        if (info.tag == nullptr) {
            error(rangeOf(info.declaration->name), "no integer type can hold the numbers of '{}'", info.name);
            info.tag = types.int64;
        }
        for (size_t i = 0; i < variants.size(); ++i) {
            variants[i].value = &program.integers.emplace_back(APSInt(values[i].trunc(info.tag->bits), !info.tag->isSigned));
        }
        info.variants = program.arena.copy(variants);
        info.state = State::Done;
    }

    /// One type for all errors of several enums.
    const Type* errorSet(std::vector<const Type*> members) {
        if (members.size() == 1) {
            return members[0];
        }
        // In the order of declaration, so the same errors always give one type.
        std::ranges::sort(members, {}, [&](const Type* type) {
            return std::tuple(std::string_view(type->enumeration->module->name),
                              type->enumeration->declaration->firstToken, type->name);
        });
        const Type*& type = errorSets[members];
        if (type != nullptr) {
            return type;
        }
        EnumInfo& info = program.enums.emplace_back();
        std::string name;
        std::vector<Variant> variants;
        for (const Type* member : members) {
            name += (name.empty() ? "(" : " or ") + std::string(member->name);
            for (const Variant& variant : member->enumeration->variants) {
                variants.push_back(variant);
            }
            info.hasPayload |= member->enumeration->hasPayload;
        }
        info.name = program.texts.emplace_back(name.empty() ? "(no errors)" : name + ")");
        info.members = program.arena.copy(members);
        std::vector<APSInt> values;
        finishEnum(info, variants, values, nullptr);
        info.type = types.enumeration(info.name, &info);
        return type = info.type;
    }

    /// The enums that an error type stands for.
    static std::vector<const Type*> membersOf(const Type* failure) {
        const EnumInfo& info = *failure->enumeration;
        return info.declaration != nullptr ? std::vector<const Type*>{failure}
                                           : std::vector<const Type*>(info.members.begin(), info.members.end());
    }

    void resolveStruct(StructInfo& info) {
        if (info.state != State::New) {
            return;
        }
        info.state = State::Busy;
        const Visit visit(*this, info.module, &info);
        std::vector<Field> fields;
        for (const Node* member : info.declaration->members) {
            if (const auto* method = as<FunctionDecl>(member)) {
                declareMethod(*method, info);
                continue;
            }
            const auto* declaration = as<FieldDecl>(member);
            if (declaration == nullptr || !declaration->name) {
                continue;
            }
            checkModifiers(declaration->modifiers, {"@escapes"});
            Field field{declaration->name.text, resolveValueType(declaration->type, "a field is"), nullptr,
                        declaration->modifiers.isPublic, hasAttribute(declaration->modifiers, "@escapes")};
            if (std::ranges::contains(fields, field.name, &Field::name)) {
                error(rangeOf(declaration->name), "'{}' already has a field '{}'", info.name, field.name);
                continue;
            }
            if (!isFinite(field.type, declaration->type)) {
                field.type = types.error;
            }
            field.isShared = info.isUnion;
            if (!info.isUnion) {
                checkResource(info, field.type, rangeOf(declaration->name));
            } else if (!isCopyable(field.type)) {
                // Nobody could tell whether there is something to release.
                error(rangeOf(declaration->name), "a union cannot hold {}, because that may be a resource", quoted(field.type));
            }
            if (info.isUnion && declaration->defaultValue != nullptr) {
                error(rangeOf(declaration->defaultValue), "a field of a union has no default, because only one field has a value");
            }
            fields.push_back(field);
            noteField(declaration->name, field, info);
        }
        if (info.isUnion && info.declaration->members.empty()) {
            error(rangeOf(info.declaration->name), "a union needs at least one field");
        }
        info.isPacked = hasAttribute(info.declaration->modifiers, "@packed");
        info.alignment = wantedAlignment(info.declaration->modifiers);
        info.hasOwnLayout = info.isUnion || info.isPacked || info.alignment > 1;
        for (const Field& field : fields) {
            if (const auto method = info.methods.find(field.name); method != info.methods.end()) {
                error(rangeOf(method->second->declaration->name),
                      "'{}' already has a field with this name", info.name);
            }
        }
        info.fields = program.arena.copy(fields);
        info.state = State::Done;
    }

    /// What '@align' says, or 1.
    uint64_t wantedAlignment(const Modifiers& modifiers) {
        for (const Attribute& attribute : modifiers.attributes) {
            if (attribute.name.text != "@align") {
                continue;
            }
            if (attribute.arguments.size() != 1) {
                error(rangeOf(attribute.name), "write the number of bytes, as in '@align(16)'");
                continue;
            }
            const Expr* value = checkConstant(attribute.arguments[0], types.usize, "an alignment");
            const uint64_t bytes = value->kind == ExprKind::Integer ? value->integer->getZExtValue() : 1;
            if (!std::has_single_bit(bytes) || bytes > 4096) {
                error(rangeOf(attribute.arguments[0]), "an alignment is a power of two up to 4096");
                continue;
            }
            return bytes;
        }
        return 1;
    }

    /// Makes sure that the size of a struct used by value is known, or reports
    /// that it cannot be.
    bool isFinite(const Type* type, const Node* node) {
        while (type->is(TypeKind::Array) || type->is(TypeKind::Optional) || type->is(TypeKind::Result)) {
            if (type->is(TypeKind::Result) && !isFinite(type->failure, node)) {
                return false;
            }
            type = type->element;
        }
        const TypeInfo* info = type->is(TypeKind::Struct) ? static_cast<const TypeInfo*>(type->structure)
                                                          : type->enumeration;
        if (info == nullptr) {
            return true;
        }
        if (info->state == State::Busy) {
            errorWithHint(rangeOf(node), std::format("'{}' would contain itself", type->name),
                          std::format("hold a pointer, as in '?*{}'", type->name));
            return false;
        }
        infoOf(type);
        return true;
    }

    void checkFieldDefaults(StructInfo& info) {
        if (info.defaults != State::New) {
            return;
        }
        info.defaults = State::Busy;
        const Visit visit(*this, info.module, &info);
        for (const Node* member : info.declaration->members) {
            const auto* field = as<FieldDecl>(member);
            if (field == nullptr || field->defaultValue == nullptr) {
                continue;
            }
            for (Field& target : info.fields) {
                if (target.name == field->name.text) {
                    target.defaultValue = checkConstant(field->defaultValue, target.type,
                                                        "the default of a field");
                }
            }
        }
        info.defaults = State::Done;
    }

    void resolveSignature(Function& function) {
        if (function.signature != State::New || function.isTemplate) {
            return;
        }
        function.signature = State::Busy;
        const FunctionDecl& declaration = *function.declaration;
        const Visit visit(*this, function.module, typeAround(function), &function.arguments);
        enterInlineContext(function);
        function.isUnsafe = declaration.isUnsafe;
        function.escapes = hasAttribute(declaration.modifiers, "@escapes");
        function.isNaked = hasAttribute(declaration.modifiers, "@naked");
        applyPlaces(declaration.modifiers, function);
        for (const Attribute& attribute : declaration.modifiers.attributes) {
            if (attribute.name.text != "@stepLimit") {
                continue;
            }
            if (attribute.arguments.size() != 1) {
                error(rangeOf(attribute.name), "write the number of steps, as in '@stepLimit(1000000000)'");
                continue;
            }
            const Expr* limit = checkConstant(attribute.arguments[0], types.usize, "a step limit");
            function.stepLimit = limit->kind == ExprKind::Integer ? limit->integer->getZExtValue() : 0;
        }
        if (const auto* result = as<ResultType>(declaration.result)) {
            function.isFallible = true;
            function.success = resolveType(result->value);
            if (result->error != nullptr) {
                function.result = types.result(function.success, resolveErrorType(result->error));
            } else if (declaration.body == nullptr) {
                error(rangeOf(declaration.result), "the error type must be named, because there is no body to find it in");
                function.result = types.error;
            } else {
                function.infersErrors = true;
            }
        } else if (const auto* named = as<NamedType>(declaration.result);
                   named != nullptr && named->path.size() == 1 && named->path[0].text == "Type" && declaration.body != nullptr &&
                   !function.isExtern) {
            function.result = function.success = types.typeType;
        } else {
            function.result = function.success = resolveType(declaration.result);
        }
        std::vector<const Type*> parameterTypes;
        for (size_t i = 0; i < declaration.parameters.size(); ++i) {
            const Parameter& parameter = declaration.parameters[i];
            if (parameter.kind == Parameter::Kind::Variadic) {
                function.isVariadic = true;
                if (!function.isExtern) {
                    error(rangeOf(declaration.name), "only an extern \"C\" function can take '...'");
                }
                continue;
            }
            Local* local = program.arena.create<Local>();
            local->name = parameter.name.text;
            local->range = rangeOf(parameter.name);
            for (const Name& attribute : parameter.attributes) {
                if (attribute.text == "@escapes") {
                    local->isEscaping = true;
                } else {
                    error(rangeOf(attribute), "'{}' has no meaning for a parameter", attribute.text);
                }
            }
            Expr* defaultValue = nullptr;
            if (parameter.kind != Parameter::Kind::Normal) {
                if (i != 0 || function.owner == nullptr) {
                    error(rangeOf(parameter.name),
                          "'self' is allowed only as the first parameter of a method");
                }
                local->type = selfType(function, parameter.kind);
            } else {
                local->type = resolveValueType(parameter.type, "a parameter is");
                if (parameter.defaultValue != nullptr) {
                    defaultValue = checkConstant(parameter.defaultValue, local->type,
                                                 "the default of a parameter");
                } else if (!function.defaults.empty() && function.defaults.back() != nullptr) {
                    error(rangeOf(parameter.name), "a parameter after one with a default needs one too");
                }
            }
            for (const Local* other : function.parameters) {
                if (!other->name.empty() && other->name == local->name && local->name != "_") {
                    error(rangeOf(parameter.name), "there are two parameters named '{}'", local->name);
                }
            }
            if (symbols().contains(local->name)) {
                error(rangeOf(parameter.name), "'{}' is already the name of something in this module",
                      local->name);
            } else if (findArgument(local->name) != nullptr) {
                error(rangeOf(parameter.name), "'{}' is already the name of a generic parameter", local->name);
            }
            function.parameters.push_back(local);
            if (noted != nullptr) {
                noteUse(local->range, {.kind = NameKind::Parameter, .name = std::string(local->name), .module = module,
                                       .range = local->range, .type = local->type});
            }
            function.defaults.push_back(defaultValue);
            parameterTypes.push_back(local->type);
        }
        function.signature = State::Done;
        if (!function.infersErrors) {
            function.type = types.function(function.result, parameterTypes);
        }
        if (function.isExtern || function.isExported) {
            if (!function.arguments.empty() || function.isAbstract) {
                error(rangeOf(declaration.name), "C cannot call generic functions");
            } else if (function.linkName == "main") {
                error(rangeOf(declaration.name), "the name 'main' is used by the start of the program");
            } else if (function.isExported && !exported.emplace(function.linkName, &function).second) {
                error(rangeOf(declaration.name), "another module has an extern function named '{}' as well",
                      function.name);
            }
        }
        if (hasAttribute(declaration.modifiers, "@trapHandler")) {
            checkTrapHandler(function);
        }
        if (function.isExtern || function.isExported) {
            checkExternSignature(function);
        } else if (function.isRequirement) {
            if (declaration.body != nullptr) {
                error(rangeOf(declaration.name), "a method of an interface has no body");
            }
        } else if (declaration.body == nullptr) {
            errorWithHint(rangeOf(declaration.name), std::format("'{}' has no body", function.name),
                          "write 'extern \"C\"' before it if it is defined in C");
        }
    }

    const Type* selfType(const Function& function, Parameter::Kind kind) {
        if (function.owner == nullptr) {
            return types.error;
        }
        const Type* type = function.owner->type;
        switch (kind) {
        case Parameter::Kind::SelfPointer: return types.pointer(type, false);
        case Parameter::Kind::SelfMutablePointer: return types.pointer(type, true);
        default: return type;
        }
    }

    /// `@section` and `@name` of a function or a global.
    template <typename Item>
    void applyPlaces(const Modifiers& modifiers, Item& item) {
        for (const Attribute& attribute : modifiers.attributes) {
            const std::string_view name = attribute.name.text;
            if (name != "@section" && name != "@name") {
                continue;
            }
            const Expr* value = attribute.arguments.size() == 1 ? checkConstant(attribute.arguments[0], types.string, "this name") : nullptr;
            if (value == nullptr || (value->kind == ExprKind::String && value->text.empty())) {
                error(rangeOf(attribute.name), "write a name, as in '{}(\"{}\")'", name, name == "@name" ? "_start" : ".text.boot");
            } else if (value->kind != ExprKind::String) {
                continue; // Reported already.
            } else if (name == "@section" && program.target.operatingSystem == "MacOs" && !value->text.contains(',')) {
                error(rangeOf(attribute.name), "a section of macOS has two names, as in '@section(\"__TEXT,__fast\")'");
            } else if (name == "@section") {
                item.section = value->text;
            } else if (!item.isExtern && !item.isExported) {
                errorWithHint(rangeOf(attribute.name), "only what C can see has a name for the linker", "write it with 'extern \"C\"'");
            } else {
                item.linkName = value->text;
            }
        }
    }

    /// A function that runs when a check fails.
    void checkTrapHandler(Function& function) {
        const SourceRange name = rangeOf(function.declaration->name);
        const Type* wanted = coreType("TrapInfo");
        if (program.trapHandler != nullptr) {
            error(name, "'{}' already has '@trapHandler'", program.trapHandler->name);
        } else if (function.parameters.size() != 1 || function.parameters[0]->type != wanted || !function.result->is(TypeKind::Never) ||
                   function.isExtern || function.isExported || function.isTemplate || function.owner != nullptr) {
            error(name, "a trap handler looks like 'never onTrap(TrapInfo info)'");
        } else {
            program.trapHandler = &function;
        }
    }

    void checkExternSignature(Function& function) {
        if (function.isFallible) {
            error(rangeOf(function.declaration->result), "C has no error results");
            return;
        }
        bool hasPointer = false;
        const auto examine = [&](const Type* type, const Node* node) {
            const Type* inner = type->is(TypeKind::Optional) ? type->element : type;
            const bool isPointer = inner->is(TypeKind::Pointer) || inner->is(TypeKind::Function);
            hasPointer |= isPointer;
            if (isPointer || type->isError() || type->is(TypeKind::Void) || type->is(TypeKind::Never) ||
                type->is(TypeKind::Bool) || type->is(TypeKind::Character) ||
                type->isNumber() || isPlainEnum(type)) {
                return;
            }
            if (type->is(TypeKind::Struct)) {
                resolveStruct(*type->structure);
            }
            if (!type->is(TypeKind::Array) && existsInC(type)) {
                hasPointer |= holdsPointer(type);
                return;
            }
            const bool never = type->is(TypeKind::Slice) || type->is(TypeKind::Optional);
            errorWithHint(rangeOf(node),
                          never ? std::format("C has no type like {}", quoted(type))
                                : std::format("C cannot have a value of type {}", quoted(type)),
                          never && type->is(TypeKind::Slice) ? "pass its '.pointer' and '.length'"
                                                             : "pass a pointer to it");
        };
        const FunctionDecl& declaration = *function.declaration;
        examine(function.result, declaration.result);
        for (size_t i = 0; i < function.parameters.size(); ++i) {
            const Node* node = declaration.parameters[i].type;
            examine(function.parameters[i]->type, node != nullptr ? node : declaration.result);
        }
        // The compiler cannot see what C does with a pointer.
        function.isUnsafe |= function.isExtern && (hasPointer || function.isVariadic);
    }

    bool isPlainEnum(const Type* type) {
        if (!type->is(TypeKind::Enum)) {
            return false;
        }
        resolveEnum(*type->enumeration);
        return !type->enumeration->hasPayload && type->enumeration->declaration != nullptr;
    }

    void resolveGlobal(Global& global) {
        if (global.state != State::New) {
            return;
        }
        global.state = State::Busy;
        const GlobalDecl& declaration = *global.declaration;
        const Visit visit(*this, global.module, nullptr);
        const Type* wanted = declaration.type != nullptr
                                 ? resolveValueType(declaration.type, "a global is")
                                 : nullptr;
        global.type = wanted;
        applyPlaces(declaration.modifiers, global);
        if ((global.isExtern || global.isExported) && wanted != nullptr && !wanted->isError()) {
            if (wanted->is(TypeKind::Struct)) {
                resolveStruct(*wanted->structure);
            }
            if (!existsInC(wanted)) {
                error(rangeOf(declaration.type), "C cannot have a value of type {}", quoted(wanted));
            }
        }
        if (global.isExtern) {
            global.state = State::Done;
            return;
        }
        global.value = checkConstant(declaration.value, wanted, "the value of a global");
        if (wanted == nullptr) {
            global.type = global.value->type;
        }
        global.state = State::Done;
    }

    /// Opening a project must not run code, so its file has only values.
    void checkProjectFile() {
        bool hasProject = false;
        const std::function<void(const Node*)> visit = [&](const Node* node) {
            const auto* unary = as<UnaryExpr>(node);
            if (as<CallExpr>(node) != nullptr || as<InlineFunction>(node) != nullptr ||
                (unary != nullptr && unary->op == UnaryOperator::Comptime)) {
                error(rangeOf(node), "a project file cannot call functions, so that opening a project never runs its code");
                return;
            }
            forEachChild(node, visit);
        };
        for (const Node* item : module->tree.items) {
            const auto* global = as<GlobalDecl>(item);
            if (global == nullptr) {
                if (as<ErrorNode>(item) == nullptr) {
                    error(rangeOf(item), "a project file has only values");
                }
                continue;
            }
            hasProject |= global->name.text == "project";
            visit(item);
        }
        if (!hasProject) {
            errorWithHint({0, 0}, "a project file needs a value with the name 'project'",
                          "write 'Project project = Project { name = \"example\" };'");
        }
    }

    /// Whether a name stands before a dot anywhere, also in code for other systems that was left out.
    static bool isMentioned(const Module& module, std::string_view name) {
        const auto& tokens = module.tree.source.tokens;
        for (size_t i = 1; i < tokens.size(); ++i) {
            // The end of 'import std.name.other;' does not count.
            if (tokens[i].kind == TokenKind::Dot && module.file->text(tokens[i - 1].range) == name &&
                (i < 2 || (tokens[i - 2].kind != TokenKind::Dot && tokens[i - 2].kind != TokenKind::Import))) {
                return true;
            }
        }
        return false;
    }

    void reportUnusedImports() {
        for (Module& item : set.modules) {
            // With an error somewhere, the use may just not have been reached.
            if (set.hasErrors()) {
                return;
            }
            for (const auto& [name, symbol] : symbolsOf[&item]) {
                if (symbol.import != nullptr && !symbol.isUsed && !symbol.isPublic && !item.isSample && !isMentioned(item, name)) {
                    item.diagnostics.warning(symbol.range, std::format("the import '{}' is not used", name),
                                             "remove it");
                }
            }
        }
    }

    void checkMain() {
        for (const Module& each : set.modules) {
            if (each.testing != nullptr) {
                program.startTest = symbolsOf[each.testing].at("startTest").function;
                program.endTest = symbolsOf[each.testing].at("endTest").function;
            }
        }
        if (!program.target.hasSystem()) {
            return; // It starts wherever it wants.
        }
        const auto found = symbols().find("main");
        if (found != symbols().end() && found->second.function != nullptr && found->second.function->isTemplate) {
            error(found->second.range, "'main' cannot be generic");
            return;
        }
        if (found == symbols().end() || found->second.function == nullptr) {
            return;
        }
        Function* main = found->second.function;
        const SourceRange range = rangeOf(main->declaration->name);
        if (main->isExtern || main->isExported) {
            // Reported with its signature.
        } else if (!main->parameters.empty()) {
            error(range, "'main' takes no parameters");
        } else if (main->isFallible && main->success->is(TypeKind::Void)) {
            // The start of the program prints the error.
        } else if (!main->result->is(TypeKind::Void) && main->result != types.int32 &&
                   !main->result->isError() && !main->result->is(TypeKind::Never)) {
            error(range, "'main' returns void, int32 or !void, not {}", quoted(main->result));
        }
        program.main = main;
    }

    // ------------------------------------------------------------ constants

    static bool isConstant(const Expr* expr) {
        switch (expr->kind) {
        case ExprKind::Integer:
        case ExprKind::Float:
        case ExprKind::Null:
        case ExprKind::String:
        case ExprKind::Unknown:
        case ExprKind::Function: return true;
        case ExprKind::Variant:
        case ExprKind::Struct:
        case ExprKind::Array:
            return std::ranges::all_of(expr->items, [](const Expr* item) { return item == nullptr || isConstant(item); });
        case ExprKind::Fill: return isConstant(expr->a);
        case ExprKind::Type: return true;
        case ExprKind::Address: return isConstantPlace(expr->a);
        case ExprKind::MakeSlice: return isConstant(expr->a) && isConstant(expr->b);
        case ExprKind::Convert:
            return (expr->conversion == Conversion::Wrap || expr->conversion == Conversion::Relax ||
                    expr->conversion == Conversion::Capture) &&
                   isConstant(expr->a);
        default: return false;
        }
    }

    /// Whether the address of a place is known before the program runs.
    static bool isConstantPlace(const Expr* expr) {
        switch (expr->kind) {
        case ExprKind::Global: return !expr->global->isThreadLocal;
        case ExprKind::Field: return isConstantPlace(expr->a);
        case ExprKind::Element: return expr->b->kind == ExprKind::Integer && isConstantPlace(expr->a);
        default: return false;
        }
    }

    /// Whether a value depends on a parameter of the generic code around it.
    static bool hasUnknown(const Expr* expr) {
        return expr != nullptr &&
               (expr->kind == ExprKind::Unknown || hasUnknown(expr->a) || hasUnknown(expr->b) || hasUnknown(expr->c) ||
                std::ranges::any_of(expr->items, hasUnknown));
    }

    static bool isZero(const Expr* expr) {
        switch (expr->kind) {
        case ExprKind::Integer: return expr->integer->isZero();
        case ExprKind::Float: return expr->real->isPosZero();
        case ExprKind::Null: return true;
        case ExprKind::Struct:
        case ExprKind::Array:
            return std::ranges::all_of(expr->items, [](const Expr* item) { return item == nullptr || isZero(item); });
        case ExprKind::Fill: return expr->type->length == 0 || isZero(expr->a);
        default: return false;
        }
    }
    /// Whether a constant would take more than 16 MiB of the program.
    bool isHugeConstant(const Expr* expr) {
        return !isAbstract(expr->type) && layoutOf(expr->type).size > (1u << 24) && !isZero(expr);
    }

    /// Checks a value that must be known while compiling. `wanted` may be null.
    Expr* checkConstant(const Node* node, const Type* wanted, std::string_view what) {
        const Body outer = enterComptime();
        Expr* value = checkValue(node, wanted);
        value = wanted != nullptr ? coerce(value, wanted) : settle(value);
        body = outer;
        return computeConstant(value, node, what);
    }

    /// Code that runs while compiling stands outside of the function around it,
    /// but it can use constants from there.
    Body enterComptime() {
        Body inner;
        inner.locals = body.locals;
        inner.outerLocals = body.locals.size();
        return std::exchange(body, std::move(inner));
    }

    Expr* computeConstant(Expr* value, const Node* node, std::string_view what) {
        const SourceRange range = rangeOf(node);
        if (value->kind == ExprKind::Error || value->type->isError()) {
            return errorExpr(range);
        }
        if (!isConstant(value) && (hasUnknown(value) || module->hasSyntaxErrors)) {
            // Checked again when the arguments are known, or the code is complete.
            return make(ExprKind::Unknown, value->type, value->range);
        }
        if (!isConstant(value)) {
            const Evaluation result = evaluate(program, *value, [&](Function& function) { return prepareToRun(function); });
            if (!isGood(result, range, what)) {
                return result.status == Evaluation::Status::Unknown ? make(ExprKind::Unknown, value->type, range)
                                                                    : errorExpr(range);
            }
            value = result.value;
        }
        if (isHugeConstant(value)) {
            errorWithHint(range, "this constant would make the program very large",
                          "only an array of zeros may be this long");
            return errorExpr(range);
        }
        return value;
    }

    /// Reports why code could not run while compiling.
    bool isGood(const Evaluation& result, SourceRange range, std::string_view what) {
        if (result.status == Evaluation::Status::Failed) {
            errorWithHint(range, std::format("{} must be a constant: {}", what, result.problem), result.trace);
        }
        return result.status == Evaluation::Status::Done;
    }

    bool prepareToRun(Function& function) {
        checkBody(function);
        return function.check == State::Done && !function.isBroken && function.body != nullptr;
    }

    /// `comptime { ... }`
    void runBlock(const Block& block) {
        const SourceRange range = rangeOf(&block);
        const Body outer = enterComptime();
        Function& function = comptimeBlocks.emplace_back();
        function.name = "comptime";
        function.module = module;
        function.file = module->file.get();
        function.result = function.success = types.voidType;
        function.type = types.function(types.voidType, {});
        body.function = &function;
        const size_t errorCount = errorsFound;
        function.body = checkBlock(block);
        body = outer;
        if (errorsFound == errorCount) {
            isGood(execute(program, function, [&](Function& other) { return &other == &function || prepareToRun(other); }),
                   range, "this block");
        }
    }

    /// Gives a constant a place, so its address can be taken.
    Global* makeGlobal(std::string_view name, Expr* value) {
        const bool isKept = !isAbstract(value->type) && value->kind != ExprKind::Unknown;
        Global& global = (isKept ? program.globals : abstractGlobals).emplace_back();
        global.name = name;
        global.type = value->type;
        global.value = value;
        global.module = module;
        global.state = State::Done;
        return &global;
    }

    // ------------------------------------------------------------ scopes and flow

    using Facts = std::vector<const Local*>;

    static Facts unite(Facts a, const Facts& b) {
        for (const Local* local : b) {
            if (!std::ranges::contains(a, local)) {
                a.push_back(local);
            }
        }
        return a;
    }
    static Facts common(const Facts& a, const Facts& b) {
        Facts result;
        std::ranges::copy_if(a, std::back_inserter(result),
                             [&](const Local* local) { return std::ranges::contains(b, local); });
        return result;
    }

    struct ConditionFacts {
        Facts whenTrue;
        Facts whenFalse;
    };
    static ConditionFacts factsOf(const Expr* condition) {
        switch (condition->kind) {
        case ExprKind::Unary: {
            ConditionFacts facts = factsOf(condition->a);
            std::swap(facts.whenTrue, facts.whenFalse);
            return facts;
        }
        case ExprKind::And: {
            const ConditionFacts a = factsOf(condition->a);
            const ConditionFacts b = factsOf(condition->b);
            return {unite(a.whenTrue, b.whenTrue), common(a.whenFalse, b.whenFalse)};
        }
        case ExprKind::Or: {
            const ConditionFacts a = factsOf(condition->a);
            const ConditionFacts b = factsOf(condition->b);
            return {common(a.whenTrue, b.whenTrue), unite(a.whenFalse, b.whenFalse)};
        }
        case ExprKind::Binary: {
            const Expr* value = condition->b->kind == ExprKind::Null   ? condition->a
                                : condition->a->kind == ExprKind::Null ? condition->b
                                                                       : nullptr;
            if (value == nullptr || value->kind != ExprKind::Local || value->local->isMutable) {
                return {};
            }
            if (condition->binary == BinaryOperator::NotEqual) {
                return {{value->local}, {}};
            }
            if (condition->binary == BinaryOperator::Equal) {
                return {{}, {value->local}};
            }
            return {};
        }
        default: return {};
        }
    }

    /// What holds after two branches, given how each of them ended.
    void joinBranches(bool firstReachable, const Facts& first) {
        if (!body.isReachable) {
            body.present = first;
        } else if (firstReachable) {
            body.present = common(first, body.present);
        }
        body.isReachable |= firstReachable;
    }

    Local* findLocal(std::string_view name) const {
        for (size_t i = body.locals.size(); i-- > 0;) {
            if (body.locals[i]->name == name) {
                return body.locals[i];
            }
        }
        return nullptr;
    }

    Local* declareLocal(const Name& name, const Type* type, bool isMutable) {
        Local* local = program.arena.create<Local>();
        local->name = name.text;
        local->range = name ? rangeOf(name) : SourceRange{};
        local->type = type;
        local->isMutable = isMutable;
        if (!name || name.text == "_") {
            return local;
        }
        if (findLocal(name.text) != nullptr) {
            error(rangeOf(name), "'{}' is already declared in this function", name.text);
        } else if (symbols().contains(name.text)) {
            error(rangeOf(name), "'{}' is already the name of something in this module", name.text);
        } else if (findArgument(name.text) != nullptr) {
            error(rangeOf(name), "'{}' is already the name of a generic parameter", name.text);
        } else if (types.find(name.text) != nullptr || isBuiltinFunction(name.text)) {
            error(rangeOf(name), "'{}' is a built-in name", name.text);
        }
        body.locals.push_back(local);
        noteLocal(local->range, *local);
        return local;
    }

    // ------------------------------------------------------------ bodies

    /// The first statement that is not just assembly, or null.
    static const Stmt* findOther(const Stmt* stmt) {
        if (stmt == nullptr) {
            return nullptr; // Reported already.
        }
        if (stmt->kind == StmtKind::Block) {
            for (const Stmt* inner : stmt->statements) {
                if (const Stmt* other = findOther(inner)) {
                    return other;
                }
            }
            return nullptr;
        }
        const bool isPlain = stmt->kind == StmtKind::Asm &&
                             std::ranges::all_of(stmt->operands, [](const AssemblyOperand& each) { return each.value == nullptr; });
        return isPlain ? nullptr : stmt;
    }

    void checkBody(Function& function) {
        if (function.check != State::New || function.isTemplate || function.isRequirement ||
            function.declaration->body == nullptr) {
            return;
        }
        resolveSignature(function);
        if (function.signature != State::Done) {
            return;
        }
        function.check = State::Busy;
        // This may happen in the middle of another body, which `visit` keeps.
        const Visit visit(*this, function.module, typeAround(function), &function.arguments);
        enterInlineContext(function);
        const Node* const outerCalled = std::exchange(calledNode, nullptr);
        ++bodyDepth;
        body.function = &function;
        body.buildsType = function.success != nullptr && function.success->is(TypeKind::Type);
        for (Local* parameter : function.parameters) {
            if (parameter->name != "_") {
                body.locals.push_back(parameter);
            }
        }
        const size_t errorCount = errorsFound;
        const size_t unknownCount = unknownsFound;
        function.body = checkBlock(*function.declaration->body);
        const bool isKnown = unknownsFound == unknownCount;
        function.isUncertain = body.isUncertain || !isKnown;
        const SourceRange name = rangeOf(function.declaration->name);
        const Type* success = function.success;
        if (function.isNaked) {
            if (const Stmt* stmt = findOther(function.body)) {
                error(stmt->range, "a function with '@naked' has only assembly without values, because nothing prepares the stack for more");
            }
        } else if (body.isReachable && !body.isUncertain && !success->isError()) {
            if (success->is(TypeKind::Never)) {
                error(name, "{} returns never, but its end can be reached", described(function));
            } else if (!success->is(TypeKind::Void)) {
                error(name, "{} must return {} on every path", described(function), withArticle(success));
            }
        }
        if (function.infersErrors) {
            function.result = types.result(success, errorSet(function.errors));
            std::vector<const Type*> parameters;
            for (const Local* parameter : function.parameters) {
                parameters.push_back(parameter->type);
            }
            function.type = types.function(function.result, parameters);
        }
        if (errorsFound == errorCount && isKnown && !set.hasSyntaxErrors()) {
            // The scopes of a capturing function are checked with those around it.
            const auto context = inlineContexts.find(&function);
            const bool isCapturing = context != inlineContexts.end() && !context->second.captures.empty();
            for (ScopeProblem& problem : isCapturing ? std::vector<ScopeProblem>{} : checkScopes(function, [this](const Type* type) { infoOf(type); })) {
                errorWithHint(problem.range, std::move(problem.message), std::move(problem.hint));
            }
            for (ScopeProblem& problem : checkMoves(function, [this](const Type* type) { return isUnlimited(type); })) {
                errorWithHint(problem.range, std::move(problem.message), std::move(problem.hint));
            }
        }
        function.isBroken = errorsFound != errorCount;
        function.check = State::Done;
        --bodyDepth;
        calledNode = outerCalled;
    }

    Stmt* checkBlock(const Block& block) {
        Stmt* stmt = makeStmt(StmtKind::Block, rangeOf(&block));
        const size_t scope = body.locals.size();
        std::vector<Stmt*> statements;
        for (const Node* node : block.statements) {
            if (body.isReachable) {
                body.isCutOff = false;
            } else if (body.isCutOff) {
                break;
            }
            if (!body.isReachable && !body.reportedUnreachable && node->kind != NodeKind::ErrorNode) {
                error(rangeOf(node), "this code can never run");
                body.reportedUnreachable = true;
            }
            if (Stmt* statement = checkStatement(node)) {
                statements.push_back(statement);
            }
        }
        body.locals.resize(scope);
        stmt->statements = program.arena.copy(statements);
        return stmt;
    }

    /// Returns null for a statement that is not usable because of an error.
    Stmt* checkStatement(const Node* node) {
        const SourceRange range = rangeOf(node);
        switch (node->kind) {
        case NodeKind::ErrorNode: ++errorsFound; return nullptr;
        case NodeKind::Block: return checkBlock(*as<Block>(node));
        case NodeKind::LocalStmt: return checkLocal(*as<LocalStmt>(node));
        case NodeKind::AssignStmt: return checkAssign(*as<AssignStmt>(node));
        case NodeKind::CallStmt: return checkCallStatement(*as<CallStmt>(node));
        case NodeKind::JumpExpr: return checkJump(*as<JumpExpr>(node));
        case NodeKind::IfStmt: return checkIf(*as<IfStmt>(node));
        case NodeKind::WhileStmt: return checkWhile(*as<WhileStmt>(node));
        case NodeKind::ForStmt: return checkFor(*as<ForStmt>(node));
        case NodeKind::DeferStmt: {
            const auto& defer = *as<DeferStmt>(node);
            if (defer.onErrorOnly && !body.function->isFallible) {
                errorWithHint(range, std::format("'{}' cannot fail, so this never runs", body.function->name),
                              "use 'defer'");
            }
            Stmt* stmt = makeStmt(StmtKind::Defer, range);
            stmt->onErrorOnly = defer.onErrorOnly;
            const int outer = std::exchange(body.deferLoops, static_cast<int>(body.loops.size()));
            const Facts before = body.present;
            const size_t errorCount = errorsFound;
            stmt->body = checkStatement(defer.body);
            if (!body.isReachable) {
                // A jump out of it was reported already.
                if (errorsFound == errorCount) {
                    error(range, "a 'defer' must reach its end");
                }
                body.isReachable = true;
            }
            body.present = before;
            body.deferLoops = outer;
            return stmt->body != nullptr ? stmt : nullptr;
        }
        case NodeKind::UnsafeStmt: {
            const Node* inner = as<UnsafeStmt>(node)->body;
            if (inner->kind != NodeKind::Block) {
                const bool outer = std::exchange(body.inUnsafe, true);
                Stmt* stmt = checkAssembly(*as<AsmStmt>(inner));
                body.inUnsafe = outer;
                return stmt;
            }
            const bool outer = std::exchange(body.inUnsafe, true);
            Stmt* stmt = checkBlock(*as<Block>(inner));
            body.inUnsafe = outer;
            return stmt;
        }
        case NodeKind::SwitchExpr: {
            Stmt* stmt = makeStmt(StmtKind::Expr, range);
            stmt->value = checkSwitch(*as<SwitchExpr>(node), nullptr, true);
            if (stmt->value->type->is(TypeKind::Never)) {
                body.isReachable = false;
            }
            return stmt;
        }
        case NodeKind::AsmStmt: return checkAssembly(*as<AsmStmt>(node));
        default: return checkComptime(*as<ComptimeStmt>(node));
        }
    }

    Stmt* checkComptime(const ComptimeStmt& node) {
        const SourceRange range = rangeOf(&node);
        if (const auto* block = as<Block>(node.body)) {
            runBlock(*block);
            return nullptr;
        }
        if (const auto* local = as<LocalStmt>(node.body)) {
            if (local->isMutable) {
                errorWithHint(range, "a compile-time variable cannot change", "use 'comptime val'");
            }
            const Type* wanted = local->type != nullptr ? resolveValueType(local->type, "a variable is") : nullptr;
            Expr* value = checkConstant(local->value, wanted, "this value");
            if (value->type->is(TypeKind::Void) || value->type->is(TypeKind::Never)) {
                error(value->range, "this gives no value");
                value = errorExpr(value->range);
            } else if (value->kind == ExprKind::Null && wanted == nullptr) {
                error(value->range, "the type of 'null' is not known here");
                value = errorExpr(value->range);
            }
            Local* made = declareLocal(local->name, value->type, false);
            made->constant = makeGlobal(local->name.text, value);
            return nullptr;
        }
        if (const auto* choice = as<IfStmt>(node.body)) {
            return checkComptimeIf(*choice);
        }
        if (const auto* loop = as<ForStmt>(node.body)) {
            return checkComptimeFor(*loop);
        }
        errorWithHint(range, "a loop that runs while compiling is 'comptime for'",
                      "put other loops in a function, and call it with 'comptime'");
        return nullptr;
    }

    /// Repeats the body for each element. The element is a constant, so the
    /// body can do something else for each, even with other types.
    Stmt* checkComptimeFor(const ForStmt& node) {
        const SourceRange range = rangeOf(&node);
        std::vector<Expr*> elements;
        if (node.item.kind != BindingKind::Value) {
            error(rangeOf(node.item.name), "the elements of a compile-time loop are constants without an address");
        }
        if (!listElements(node, elements)) {
            return nullptr;
        }
        std::vector<Stmt*> rounds;
        const size_t scope = body.locals.size();
        const Facts before = body.present;
        body.loops.push_back({nullptr, node.label.text, false, {}});
        for (size_t i = 0; i < elements.size() && !body.isCutOff; ++i) {
            if (node.index) {
                declareConstant(node.index, typedInteger(APSInt(APInt(64, i), true), types.usize, range));
            }
            declareConstant(node.item.name, elements[i]);
            rounds.push_back(checkBlock(*node.body));
            body.locals.resize(scope);
            body.isCutOff = !body.isReachable;
        }
        body.loops.pop_back();
        body.present = before;
        Stmt* stmt = makeStmt(StmtKind::Block, range);
        stmt->statements = program.arena.copy(rounds);
        return stmt;
    }

    void declareConstant(const Name& name, Expr* value) {
        declareLocal(name, value->type, false)->constant = makeGlobal(name.text, value);
    }

    /// Finds out what a compile-time loop goes over. Returns false if that is
    /// not known, because of an error or because the code is generic.
    bool listElements(const ForStmt& node, std::vector<Expr*>& elements) {
        constexpr uint64_t most = 10'000;
        const SourceRange range = rangeOf(node.sequence);
        const auto tooMany = [&] {
            error(range, "a compile-time loop has at most {} elements", most);
            return false;
        };
        if (node.isRange) {
            const Body outer = enterComptime();
            Expr* low = checkValue(node.sequence, nullptr);
            Expr* high = checkValue(node.rangeEnd, nullptr);
            const bool isGood = unify(low, high);
            body = outer;
            low = isGood ? computeConstant(low, node.sequence, "the start of this loop") : low;
            high = isGood ? computeConstant(high, node.rangeEnd, "the end of this loop") : high;
            body.isUncertain |= low->kind == ExprKind::Unknown || high->kind == ExprKind::Unknown;
            if (!isGood || low->kind != ExprKind::Integer || high->kind != ExprKind::Integer) {
                return false;
            }
            const APSInt end = widened(*high->integer);
            for (APSInt i = widened(*low->integer); node.isInclusive ? i <= end : i < end; ++i) {
                if (elements.size() == most) {
                    return tooMany();
                }
                elements.push_back(typedInteger(i, low->type, range));
            }
            return true;
        }
        Expr* sequence = checkConstant(node.sequence, nullptr, "what this loop goes over");
        const Type* type = sequence->type;
        if (type->isError()) {
            return false;
        }
        if (!type->isRow() && !type->is(TypeKind::Slice)) {
            error(range, "a loop goes over a range, an array or a slice, not {}", quoted(type));
            return false;
        }
        if (sequence->kind == ExprKind::Unknown) {
            body.isUncertain = true;
            return false;
        }
        Expr* place = make(ExprKind::Global, type, range);
        place->global = makeGlobal("elements", sequence);
        const bool isArray = type->isRow();
        const uint64_t length = isArray                                ? type->length
                                : sequence->kind == ExprKind::String   ? sequence->text.size()
                                : sequence->kind == ExprKind::MakeSlice ? sequence->b->integer->getZExtValue()
                                                                       : 0;
        if (length > most) {
            return tooMany();
        }
        for (uint64_t i = 0; i < length; ++i) {
            Expr* element = make(isArray ? ExprKind::Element : ExprKind::SliceElement, type->element, range, place);
            element->b = typedInteger(APSInt(APInt(64, i), true), types.usize, range);
            elements.push_back(computeConstant(element, node.sequence, "an element of this loop"));
        }
        return true;
    }

    // ------------------------------------------------------------ reflection

    std::vector<const Type*> reflected; ///< The structs that a FieldInfo can belong to.
    std::map<const Type*, Global*> infos;
    std::unordered_map<const Type*, bool> copyable;

    /// One of the names that need no import, or null.
    Symbol* coreSymbol(std::string_view name) {
        Symbols& core = symbolsOf[&set.core];
        const auto found = core.find(name);
        if (found != core.end() && found->second.isPublic) {
            return &found->second;
        }
        if (module->projects == nullptr) {
            return nullptr;
        }
        Symbols& projects = symbolsOf[module->projects];
        const auto known = projects.find(name);
        return known != projects.end() && known->second.isPublic ? &known->second : nullptr;
    }

    /// Where that symbol is.
    Module* coreModuleOf(std::string_view name) {
        const auto found = symbolsOf[&set.core].find(name);
        return (found != symbolsOf[&set.core].end() && found->second.isPublic) || module->projects == nullptr ? &set.core : module->projects;
    }

    const Type* coreType(std::string_view name) { return symbolsOf[&set.core].at(name).type; }

    Expr* numberExpr(uint64_t value, const Type* type) { return typedInteger(APSInt(APInt(64, value), true), type, {}); }
    Expr* structExpr(const Type* type, const std::vector<Expr*>& items) {
        Expr* expr = make(ExprKind::Struct, type, {});
        expr->items = program.arena.copy(items);
        return expr;
    }
    /// A slice of constants that stay in the program.
    Expr* listExpr(const Type* element, const std::vector<Expr*>& items) {
        const Type* type = types.array(element, items.size());
        Expr* array = make(ExprKind::Array, type, {});
        array->items = program.arena.copy(items);
        Expr* place = make(ExprKind::Global, type, {});
        place->global = makeGlobal("info", array);
        if (items.empty()) {
            // There is no first element, but the pointer must not be null.
            Expr* start = make(ExprKind::Address, types.pointer(element, false), {}, place);
            Expr* slice = make(ExprKind::MakeSlice, types.slice(element, false), {}, start);
            slice->b = numberExpr(0, types.usize);
            return slice;
        }
        Expr* first = make(ExprKind::Element, element, {}, place);
        first->b = numberExpr(0, types.usize);
        Expr* slice = make(ExprKind::MakeSlice, types.slice(element, false), {},
                           make(ExprKind::Address, types.pointer(element, false), {}, first));
        slice->b = numberExpr(items.size(), types.usize);
        return slice;
    }

    /// `typeInfo<T>()`
    Expr* describeType(const Type* type, SourceRange range) {
        Global*& known = infos[type];
        if (known == nullptr) {
            const Type* fieldType = coreType("FieldInfo");
            const Type* variantType = coreType("VariantInfo");
            std::vector<Expr*> fields;
            std::vector<Expr*> variants;
            infoOf(type);
            if (type->is(TypeKind::Struct)) {
                layoutOf(type);
                const List<Field> all = type->structure->fields;
                for (size_t i = 0; i < all.size(); ++i) {
                    fields.push_back(structExpr(fieldType, {textExpr(std::string(all[i].name), types.string, {}),
                                                            textExpr(toString(all[i].type), types.string, {}),
                                                            numberExpr(all[i].offset, types.usize),
                                                            booleanExpr(all[i].isPublic || type->structure->isForeign, {}),
                                                            numberExpr(reflected.size(), types.usize),
                                                            numberExpr(i, types.usize)}));
                }
                reflected.push_back(type);
            } else if (type->is(TypeKind::Enum)) {
                for (const Variant& variant : type->enumeration->variants) {
                    variants.push_back(structExpr(
                        variantType, {textExpr(std::string(variant.name), types.string, {}),
                                      typedInteger(widened(*variant.value), types.find("int128"), {}),
                                      numberExpr(variant.payload.size(), types.usize)}));
                }
            }
            Expr* kind = make(ExprKind::Variant, coreType("TypeKind"), {});
            kind->index = kindOf(type);
            const Layout layout = layoutOf(type);
            known = makeGlobal("typeInfo", structExpr(coreType("TypeInfo"),
                                                      {kind, textExpr(toString(type), types.string, {}),
                                                       numberExpr(layout.size, types.usize),
                                                       numberExpr(layout.alignment, types.usize),
                                                       listExpr(fieldType, fields), listExpr(variantType, variants),
                                                       booleanExpr(isCopyable(type), {})}));
        }
        Expr* expr = make(ExprKind::Global, known->type, range);
        expr->global = known;
        return expr;
    }

    /// The place of a kind in the enum of `core.cru`.
    static uint64_t kindOf(const Type* type) {
        switch (type->kind) {
        case TypeKind::Bool: return 0;
        case TypeKind::Integer: return 1;
        case TypeKind::Float: return 2;
        case TypeKind::Character: return 3;
        case TypeKind::Struct: return type->structure->isUnion ? 12 : 4;
        case TypeKind::Enum: return 5;
        case TypeKind::Pointer: return 6;
        case TypeKind::Slice: return 7;
        case TypeKind::Array: return 8;
        case TypeKind::Vector: return 13;
        case TypeKind::Optional: return 9;
        case TypeKind::Capturing:
        case TypeKind::Function: return 10;
        case TypeKind::InterfacePointer: return 11;
        default: return 14;
        }
    }

    /// The struct and the field that a constant of type FieldInfo describes.
    /// The struct is null after an error, or if they are not known.
    std::pair<const Type*, size_t> describedField(const Local* local, SourceRange range) {
        const Expr* value = local->constant != nullptr ? local->constant->value : nullptr;
        if (value == nullptr) {
            errorWithHint(range, "the field must be known while compiling", "use 'comptime for' or 'comptime val'");
            return {};
        }
        if (value->kind != ExprKind::Struct) {
            return {};
        }
        return {reflected.at(value->items[4]->integer->getZExtValue()), value->items[5]->integer->getZExtValue()};
    }
    /// The local constant with this name, if it is a FieldInfo.
    const Local* findFieldInfo(std::string_view name) {
        const Local* local = findLocal(name);
        return local != nullptr && local->type == coreType("FieldInfo") ? local : nullptr;
    }

    /// `field.pointerIn(pointer)`
    Expr* checkFieldOf(const CallExpr& node, const Local* local) {
        const SourceRange range = rangeOf(&node);
        const auto [type, index] = describedField(local, range);
        Expr* pointer = node.arguments.size() == 1 ? settle(checkValue(node.arguments[0], nullptr)) : nullptr;
        if (pointer == nullptr) {
            error(range, "'pointerIn' takes one argument, a pointer to the struct");
        }
        if (type == nullptr || pointer == nullptr || pointer->type->isError()) {
            return errorExpr(range);
        }
        if (!pointer->type->is(TypeKind::Pointer) || pointer->type->element != type) {
            error(pointer->range, "this is a field of '{}', and {} is no pointer to one", toString(type), quoted(pointer->type));
            return errorExpr(range);
        }
        const Field& field = type->structure->fields[index];
        if (field.isShared && !body.inUnsafe) {
            errorWithHint(range, "a field of a union is unsafe to use", "write 'unsafe' before it");
        }
        Expr* place = make(ExprKind::Field, field.type, range, make(ExprKind::Dereference, type, range, pointer));
        place->index = index;
        if (!requireAligned(place)) {
            return errorExpr(range);
        }
        return make(ExprKind::Address, types.pointer(field.type, pointer->type->isMutable), range, place);
    }

    /// Only the branch that is taken is checked, so the other one may use what
    /// does not exist on this system or for this type.
    Stmt* checkComptimeIf(const IfStmt& first) {
        const Node* node = &first;
        while (const auto* branch = as<IfStmt>(node)) {
            const Expr* condition = checkConstant(branch->condition, types.boolean, "the condition");
            if (condition->kind == ExprKind::Unknown) {
                body.isUncertain = true;
                return nullptr;
            }
            if (condition->kind != ExprKind::Integer) {
                return nullptr;
            }
            if (!condition->integer->isZero()) {
                node = branch->thenBody;
                break;
            }
            node = branch->elseBody;
        }
        if (node == nullptr) {
            return nullptr;
        }
        Stmt* stmt = checkBlock(*as<Block>(node));
        body.isCutOff = !body.isReachable;
        return stmt;
    }

    Stmt* checkLocal(const LocalStmt& node) {
        const Type* wanted = node.type != nullptr ? resolveValueType(node.type, "a variable is") : nullptr;
        const bool isName = node.value->kind == NodeKind::NameExpr || node.value->kind == NodeKind::MemberExpr;
        const bool isType = body.buildsType && wanted == nullptr && isName && asTypeName(node.value) != nullptr;
        Expr* value = checkValue(node.value, isType ? types.typeType : wanted);
        if (wanted != nullptr) {
            value = coerce(value, wanted);
        } else {
            value = settle(value);
            if (value->kind == ExprKind::Null) {
                errorWithHint(value->range, "the type of 'null' is not known here",
                              "write the type, as in '?int32 name = null;'");
                value = errorExpr(value->range);
            } else if (value->type->is(TypeKind::Void) || value->type->is(TypeKind::Never)) {
                error(value->range, "this gives no value");
                value = errorExpr(value->range);
            }
        }
        // Declared after its value is checked, so it cannot refer to itself.
        Stmt* stmt = makeStmt(StmtKind::Local, rangeOf(&node));
        stmt->local = declareLocal(node.name, wanted != nullptr ? wanted : value->type, node.isMutable);
        stmt->value = value;
        if (node.name.text == "_") {
            errorWithHint(rangeOf(node.name), "'_' cannot be declared", "write '_ = ...;' to discard a value");
        }
        return stmt;
    }

    Stmt* checkAssign(const AssignStmt& node) {
        Stmt* stmt = makeStmt(StmtKind::Assign, rangeOf(&node));
        const auto* name = as<NameExpr>(node.target);
        if (name != nullptr && name->name.text == "_") {
            if (node.isCompound) {
                error(rangeOf(node.target), "'_' has no value");
            }
            stmt->kind = StmtKind::Expr;
            stmt->value = settle(checkValue(node.value, nullptr));
            if (stmt->value->type->is(TypeKind::Void) || stmt->value->type->is(TypeKind::Never) ||
                stmt->value->kind == ExprKind::Null) {
                error(stmt->value->range, "there is no value here to discard");
            }
            return stmt;
        }
        // The target keeps its declared type, even where it is known not to be
        // null.
        const Node* const outer = std::exchange(assignedNode, node.isCompound ? nullptr : node.target);
        Expr* target = checkPlace(node.target);
        assignedNode = outer;
        if (!requireMutable(target, "assign to")) {
            checkValue(node.value, target->type);
            return nullptr;
        }
        stmt->target = target;
        if (!node.isCompound) {
            stmt->value = coerce(checkValue(node.value, target->type), target->type);
            if (const Field* field = bitFieldOf(target)) {
                checkBits(*field, stmt->value);
            }
            return stmt;
        }
        stmt->isCompound = true;
        stmt->binary = node.op;
        Expr* right = checkValue(node.value, target->type);
        if (isShift(node.op)) {
            right = settle(right);
        }
        // Checks the types as for `target op value`.
        Expr* whole = binaryOperation(node.op, target, right, rangeOf(&node));
        if (whole->type->isError()) {
            return nullptr;
        }
        if (whole->type != target->type) {
            error(rangeOf(&node), "the result is {}, which does not fit back into {}",
                  withArticle(whole->type), withArticle(target->type));
            return nullptr;
        }
        stmt->value = whole->b;
        return stmt;
    }

    /// The text of a string token.
    std::string_view textOf(uint32_t token) {
        const Token& read = module->tree.source.tokens[token];
        std::string_view text = module->file->text(read.range);
        const bool isRaw = read.kind == TokenKind::RawString;
        const size_t quotes = isRaw ? 3 : 1;
        text = text.size() < 2 * quotes ? std::string_view() : text.substr(quotes, text.size() - 2 * quotes);
        return isRaw ? text : program.texts.emplace_back(unescape(text));
    }

    /// `asm("code") { in("reg") value, ... }`
    Stmt* checkAssembly(const AsmStmt& node) {
        const SourceRange range = rangeOf(&node);
        if (!body.inUnsafe) {
            errorWithHint(range, "inline assembly is unsafe, because the compiler does not know what it does",
                          "write 'unsafe' before it");
        }
        Stmt* stmt = makeStmt(StmtKind::Asm, range);
        std::vector<AssemblyOperand> operands;
        const bool isArm = program.target.architecture == "Arm64";
        std::set<std::string> ins;
        std::set<std::string> outs;
        bool isGood = true;
        for (const AsmOperand& operand : node.operands) {
            AssemblyOperand made{operand.kind, textOf(operand.place), nullptr};
            const SourceRange where = module->tree.source.tokens[operand.place].range;
            if ((made.place == "memory") != (operand.kind == AsmOperand::Kind::Clobber) && (made.place == "memory" || made.place == "reg")) {
                error(where, "{}", made.place == "memory" ? "only 'clobber' can name the memory" : "name the register that the code changes");
                isGood = false;
            }
            if (operand.kind == AsmOperand::Kind::In) {
                made.value = settle(checkValue(operand.value, nullptr));
            } else if (operand.kind != AsmOperand::Kind::Clobber) {
                const Node* const outer = std::exchange(assignedNode, operand.kind == AsmOperand::Kind::Out ? operand.value : nullptr);
                made.value = checkPlace(operand.value);
                assignedNode = outer;
                isGood &= requireMutable(made.value, "assign to") && requireAligned(made.value);
            }
            if (made.value != nullptr && made.value->kind != ExprKind::Error) {
                const Type* type = made.value->type;
                if (!isAbstract(type) && !fitsRegister(type)) {
                    error(made.value->range, "{} does not fit in a register", quoted(type));
                    isGood = false;
                }
            }
            isGood &= made.value == nullptr || made.value->kind != ExprKind::Error;
            if (isGood && made.place != "reg" && made.place != "memory" && (made.value == nullptr || !isAbstract(made.value->type))) {
                Register found = made.value == nullptr ? findChanged(made.place, isArm) : findRegister(made.place, made.value->type, isArm);
                // One register can bring a value in and another one out.
                const bool isIn = operand.kind != AsmOperand::Kind::Out;
                const bool isOut = operand.kind != AsmOperand::Kind::In;
                const bool isTakenIn = isIn && !ins.insert(found.family).second;
                const bool isTakenOut = isOut && !outs.insert(found.family).second;
                if (found.problem.empty() && (isTakenIn || isTakenOut)) {
                    found.problem = std::format("the register '{}' is used twice", made.place);
                }
                if (!found.problem.empty()) {
                    error(where, "{}", found.problem);
                    isGood = false;
                }
                made.place = program.texts.emplace_back(std::move(found.name));
            }
            operands.push_back(made);
        }
        stmt->code = textOf(node.code);
        stmt->operands = program.arena.copy(operands);
        return checkAssemblyText(*stmt, module->tree.source.tokens[node.code].range) && isGood ? stmt : nullptr;
    }

    /// Whether every `{0}` stands for an operand.
    bool checkAssemblyText(const Stmt& stmt, SourceRange range) {
        for (size_t at = stmt.code.find('{'); at != std::string_view::npos; at = stmt.code.find('{', at + 1)) {
            const std::optional<AssemblyReference> found = readReference(stmt.code, at);
            if (found && (found->operand >= stmt.operands.size() || stmt.operands[found->operand].value == nullptr)) {
                error(range, "there is no operand {} for this", stmt.code.substr(at, found->length));
                return false;
            }
        }
        return true;
    }

    Stmt* checkCallStatement(const CallStmt& node) {
        Expr* value = checkValue(node.call, nullptr);
        const Type* type = value->type;
        if (type->is(TypeKind::Result)) {
            errorWithHint(value->range, "this call can fail, and its error is not handled",
                          "write 'try' before it or 'catch (e) { ... }' after it");
        } else if (!type->isError() && !type->is(TypeKind::Void) && !type->is(TypeKind::Never)) {
            errorWithHint(value->range, std::format("this call gives {} that is not used", withArticle(type)),
                          "write '_ = ...;' to discard it");
        }
        Stmt* stmt = makeStmt(StmtKind::Expr, rangeOf(&node));
        stmt->value = value;
        return stmt;
    }

    Expr* checkCondition(const Node* node) {
        Expr* value = checkValue(node, types.boolean);
        if (!value->type->isError() && !value->type->is(TypeKind::Bool) && !value->type->is(TypeKind::Never)) {
            std::string hint;
            if (value->type->is(TypeKind::Optional)) {
                hint = "write '!= null'";
            } else if (value->type->is(TypeKind::Integer)) {
                hint = "write '!= 0'";
            }
            errorWithHint(value->range,
                          std::format("a condition is a bool, and this is {}",
                                      value->isUntyped ? "a number" : withArticle(value->type)),
                          hint);
            return errorExpr(value->range);
        }
        return coerce(value, types.boolean);
    }

    Stmt* checkIf(const IfStmt& first) {
        // A loop, so a long `else if` chain does not use up the stack.
        struct Branch {
            bool isReachable;
            Facts present;
        };
        std::vector<Branch> branches;
        Stmt* result = nullptr;
        Stmt* previous = nullptr;
        const Node* node = &first;
        while (const auto* branch = as<IfStmt>(node)) {
            Stmt* stmt = makeStmt(StmtKind::If, rangeOf(branch));
            stmt->value = checkCondition(branch->condition);
            const ConditionFacts facts = factsOf(stmt->value);
            const Facts before = body.present;
            const bool reachable = body.isReachable;
            body.present = unite(before, facts.whenTrue);
            stmt->body = checkBlock(*branch->thenBody);
            branches.push_back({body.isReachable, body.present});
            body.isReachable = reachable;
            body.present = unite(before, facts.whenFalse);
            (previous != nullptr ? previous->elseBody : result) = stmt;
            previous = stmt;
            node = branch->elseBody;
        }
        if (node != nullptr) {
            previous->elseBody = checkBlock(*as<Block>(node));
        }
        for (const Branch& branch : branches) {
            joinBranches(branch.isReachable, branch.present);
        }
        return result;
    }

    void checkLabel(const Name& label) {
        for (const Loop& loop : body.loops) {
            if (label && loop.label == label.text) {
                error(rangeOf(label), "there is already a loop named '{}' around this one", label.text);
            }
        }
    }

    Stmt* checkWhile(const WhileStmt& node) {
        checkLabel(node.label);
        Stmt* stmt = makeStmt(StmtKind::While, rangeOf(&node));
        stmt->value = checkCondition(node.condition);
        const ConditionFacts facts = factsOf(stmt->value);
        const Facts before = body.present;
        const bool isEndless = stmt->value->kind == ExprKind::Integer && stmt->value->integer->getBoolValue();
        const bool reachable = body.isReachable;
        body.loops.push_back({stmt, node.label.text, false, {}});
        body.present = unite(before, facts.whenTrue);
        stmt->body = checkBlock(*node.body);
        const Loop loop = std::move(body.loops.back());
        body.loops.pop_back();
        body.present = unite(before, facts.whenFalse);
        body.isReachable = reachable && !isEndless;
        if (loop.hasBreak) {
            joinBranches(true, loop.atBreak);
        }
        return stmt;
    }

    Stmt* checkFor(const ForStmt& node) {
        checkLabel(node.label);
        Expr* sequence = nullptr;
        if (!node.isRange) {
            sequence = settle(checkValue(node.sequence, nullptr));
            if (givesItems(sequence->type)) {
                return checkIteration(node, sequence);
            }
        }
        Stmt* stmt = makeStmt(node.isRange ? StmtKind::ForRange : StmtKind::ForEach, rangeOf(&node));
        const size_t scope = body.locals.size();
        const Type* itemType = types.error;
        if (node.isRange) {
            itemType = checkRange(node, *stmt);
        } else {
            itemType = checkSequence(node, *stmt, sequence);
        }
        if (node.index) {
            if (node.isRange) {
                error(rangeOf(node.index), "a loop over a range has no separate index");
            }
            stmt->index = declareLocal(node.index, types.usize, false);
        }
        stmt->local = declareLocal(node.item.name, itemType, false);
        const Facts before = body.present;
        const bool reachable = body.isReachable;
        body.loops.push_back({stmt, node.label.text, false, {}});
        stmt->body = checkBlock(*node.body);
        body.loops.pop_back();
        // The body may not run at all, so it proves nothing.
        body.present = before;
        body.isReachable = reachable;
        body.locals.resize(scope);
        return stmt;
    }

    const Type* checkRange(const ForStmt& node, Stmt& stmt) {
        stmt.isInclusive = node.isInclusive;
        Expr* low = checkValue(node.sequence, nullptr);
        Expr* high = checkValue(node.rangeEnd, nullptr);
        if (node.item.kind != BindingKind::Value) {
            error(rangeOf(node.item.name), "the numbers of a range have no address");
        }
        if (!unify(low, high)) {
            return types.error;
        }
        const Type* type = low->type;
        if (!type->isError() && !isIntegral(type) && !type->is(TypeKind::Character)) {
            error(low->range, "a range counts integers or characters, not {}", quoted(type));
            return types.error;
        }
        stmt.value = low;
        stmt.end = high;
        return type;
    }

    /// Whether the type declares 'Iterable', or is a pointer to one that does.
    bool givesItems(const Type* type) {
        const auto isIterable = [&](const TypeInfo* one) {
            const auto* interface = as<InterfaceDecl>(one->origin);
            return one->module == &set.core && interface != nullptr && interface->name.text == "Iterable";
        };
        if (type->is(TypeKind::InterfacePointer)) {
            resolveBases(*type->element->info);
            return isIterable(type->element->info) || std::ranges::any_of(type->element->info->interfaces, isIterable);
        }
        if (type->is(TypeKind::Pointer)) {
            type = type->element;
        }
        TypeInfo* const info = type->is(TypeKind::Struct) ? static_cast<TypeInfo*>(type->structure)
                               : type->is(TypeKind::Enum) ? type->enumeration
                               : type->is(TypeKind::Parameter) ? type->info
                                                               : nullptr;
        if (info == nullptr) {
            return false;
        }
        resolveBases(*info);
        return std::ranges::any_of(info->interfaces, isIterable);
    }

    /// A local that the code cannot name.
    Stmt* declareHidden(Expr* value, bool isMutable, const Name& place) {
        Stmt* stmt = makeStmt(StmtKind::Local, value->range);
        const Name name{program.texts.emplace_back(std::format("iterator #{}", program.texts.size())), place.token};
        stmt->local = declareLocal(name, value->type, isMutable);
        stmt->value = value;
        return stmt;
    }

    Expr* localValue(Local* local, SourceRange range) {
        Expr* value = make(ExprKind::Local, local->type, range);
        value->local = local;
        return value;
    }

    /// 'for (item in iterator) { ... }' is
    /// '{ var it = iterator; while (true) { val next = it.next(); if (next == null) { break; } ... } }'.
    Stmt* checkIteration(const ForStmt& node, Expr* sequence) {
        const SourceRange range = rangeOf(&node);
        const bool isPointer = sequence->type->is(TypeKind::Pointer) || sequence->type->is(TypeKind::InterfacePointer);
        if (!isPointer && !isCopyable(sequence->type) && isPlace(sequence)) {
            errorWithHint(sequence->range, std::format("{} may be a resource, which cannot be copied", quoted(sequence->type)),
                          "loop over '&var ...'");
            return nullptr;
        }
        if (node.item.kind != BindingKind::Value) {
            error(rangeOf(node.item.name), "what an iterator gives has no address");
        }
        const size_t scope = body.locals.size();
        const Facts before = body.present;
        const bool reachable = body.isReachable;
        std::vector<Stmt*> outside{declareHidden(sequence, !isPointer, node.item.name)};
        Stmt* counter = nullptr;
        if (node.index) {
            counter = declareHidden(typedInteger(APSInt(literalBits, false), types.usize, range), true, node.index);
            outside.push_back(counter);
        }

        Stmt* loop = makeStmt(StmtKind::While, range);
        loop->value = booleanExpr(true, range);
        body.loops.push_back({loop, node.label.text, false, {}});
        const size_t inner = body.locals.size();
        const auto at = [&](auto* expr) {
            expr->firstToken = node.sequence->firstToken;
            expr->endToken = node.sequence->endToken;
            return expr;
        };
        auto* iterator = at(program.arena.create<NameExpr>());
        iterator->name = {outside[0]->local->name, node.sequence->firstToken};
        auto* method = at(program.arena.create<MemberExpr>());
        method->base = iterator;
        method->name = {"next", node.sequence->firstToken};
        auto* call = at(program.arena.create<CallExpr>());
        call->callee = method;
        Expr* next = settle(checkValue(call, nullptr));
        std::vector<Stmt*> inside;
        const Type* itemType = types.error;
        Expr* item = next;
        if (next->type->is(TypeKind::Optional)) {
            Stmt* kept = declareHidden(next, false, node.item.name);
            inside.push_back(kept);
            Stmt* test = makeStmt(StmtKind::If, range);
            test->value = binaryOperation(BinaryOperator::Equal, localValue(kept->local, range),
                                          make(ExprKind::Null, next->type, range), range);
            Stmt* leave = makeStmt(StmtKind::Break, range);
            leave->loop = loop;
            test->body = makeStmt(StmtKind::Block, range);
            test->body->statements = program.arena.copy(std::vector<Stmt*>{leave});
            inside.push_back(test);
            itemType = next->type->element;
            item = convert(localValue(kept->local, range), Conversion::Unwrap, itemType);
        }
        if (counter != nullptr) {
            Stmt* index = makeStmt(StmtKind::Local, range);
            index->local = declareLocal(node.index, types.usize, false);
            index->value = localValue(counter->local, range);
            inside.push_back(index);
            Stmt* step = makeStmt(StmtKind::Assign, range);
            step->target = localValue(counter->local, range);
            step->value = typedInteger(APSInt(APInt(literalBits, 1), false), types.usize, range);
            step->isCompound = true;
            step->binary = BinaryOperator::Add;
            inside.push_back(step);
        }
        Stmt* local = makeStmt(StmtKind::Local, range);
        local->local = declareLocal(node.item.name, itemType, false);
        local->value = item;
        if (node.item.name.text == "_") {
            local->kind = StmtKind::Expr;
        }
        inside.push_back(local);
        inside.push_back(checkBlock(*node.body));
        body.locals.resize(inner);
        loop->body = makeStmt(StmtKind::Block, range);
        loop->body->statements = program.arena.copy(inside);
        body.loops.pop_back();

        outside.push_back(loop);
        Stmt* stmt = makeStmt(StmtKind::Block, range);
        stmt->statements = program.arena.copy(outside);
        body.present = before;
        body.isReachable = reachable;
        body.locals.resize(scope);
        return stmt;
    }

    const Type* checkSequence(const ForStmt& node, Stmt& stmt, Expr* sequence) {
        const Type* type = sequence->type;
        bool isAddress = false;
        bool isMutable = false;
        if (type->is(TypeKind::Pointer) && type->element->isRow()) {
            isAddress = true;
            isMutable = type->isMutable;
            sequence = make(ExprKind::Dereference, type->element, sequence->range, sequence);
            type = type->element;
        } else if (type->is(TypeKind::Slice)) {
            isAddress = true;
            isMutable = type->isMutable;
        }
        if (type->isError()) {
            return type;
        }
        if (!type->isRow() && !type->is(TypeKind::Slice)) {
            error(sequence->range, "a loop goes over a range, an array, a slice or an iterator, not {}", quoted(type));
            return types.error;
        }
        const Type* element = type->element;
        if (type->isRow()) {
            sequence = make(ExprKind::ArraySlice, types.slice(element, isMutable), sequence->range, sequence);
        }
        stmt.value = sequence;
        if (node.item.kind == BindingKind::Value) {
            if (!isCopyable(element)) {
                errorWithHint(rangeOf(node.item.name), std::format("{} may be a resource, which cannot be copied", quoted(element)),
                              isAbstract(element) ? "loop with a pointer, as in '*item in &list', or ask for ': Copyable'"
                                                  : "loop with a pointer, as in '*item in &list'");
            }
            return element;
        }
        stmt.byPointer = true;
        const bool wantsMutable = node.item.kind == BindingKind::MutablePointer;
        if (!isAddress || (wantsMutable && !isMutable)) {
            errorWithHint(rangeOf(node.item.name), "the elements cannot be reached through this pointer",
                          wantsMutable ? "loop over '&var ...'" : "loop over '&...'");
        }
        return types.pointer(element, wantsMutable);
    }

    Stmt* checkJump(const JumpExpr& node) {
        const SourceRange range = rangeOf(&node);
        if (body.function == nullptr) {
            error(range, "this is allowed only inside a function");
            return nullptr;
        }
        Stmt* stmt = nullptr;
        switch (node.jump) {
        case JumpKind::Fail: stmt = checkFail(node); break;
        case JumpKind::Return: stmt = checkReturn(node); break;
        case JumpKind::Break:
        case JumpKind::Continue: stmt = checkLoopJump(node); break;
        }
        body.isReachable = false;
        return stmt;
    }

    Stmt* checkReturn(const JumpExpr& node) {
        const SourceRange range = rangeOf(&node);
        Stmt* stmt = makeStmt(StmtKind::Return, range);
        const Type* result = body.function->success;
        if (body.deferLoops >= 0) {
            error(range, "'return' is not allowed inside 'defer'");
        }
        if (result->is(TypeKind::Never)) {
            error(range, "'{}' returns never, so it cannot return", body.function->name);
        }
        if (node.value == nullptr) {
            if (!result->is(TypeKind::Void) && !result->is(TypeKind::Never) && !result->isError()) {
                error(range, "'{}' must return {}", body.function->name, withArticle(result));
            }
            return stmt;
        }
        Expr* value = checkValue(node.value, result);
        if (value->type->is(TypeKind::Result)) {
            errorWithHint(value->range, "this can be an error", "write 'return try ...'");
            return stmt;
        }
        if (result->is(TypeKind::Void)) {
            if (!value->type->is(TypeKind::Void) && !value->type->isError()) {
                error(value->range, "'{}' returns nothing", body.function->name);
            }
            stmt->value = value;
            return stmt;
        }
        stmt->value = result->is(TypeKind::Never) ? value : coerce(value, result);
        return stmt;
    }

    /// Whether this place may leave the function with an error.
    bool canFail(SourceRange range, std::string_view word) {
        if (body.function == nullptr) {
            error(range, "'{}' is allowed only inside a function", word);
        } else if (body.deferLoops >= 0) {
            error(range, "'{}' is not allowed inside 'defer'", word);
        } else if (!body.function->isFallible) {
            errorWithHint(range, std::format("'{}' cannot fail, so '{}' is not allowed in it", body.function->name, word),
                          std::format("write '!{}' as its result type", toString(body.function->success)));
        } else {
            return true;
        }
        return false;
    }

    /// Converts an error to the error type of the function, or notes that the
    /// function can fail with it. Returns false after reporting that it may not.
    bool passError(const Type* failure, SourceRange range) {
        Function& function = *body.function;
        if (function.infersErrors) {
            for (const Type* member : membersOf(failure)) {
                if (!std::ranges::contains(function.errors, member)) {
                    function.errors.push_back(member);
                }
            }
            return true;
        }
        if (function.result->isError()) {
            return false;
        }
        const Type* wanted = function.result->failure;
        if (std::ranges::all_of(membersOf(failure), [&](const Type* member) { return member == wanted; })) {
            return true;
        }
        errorWithHint(range,
                      std::format("'{}' fails with {}, and this error is {}", function.name, withArticle(wanted),
                                  withArticle(failure)),
                      "handle it with 'catch', or leave out the error type before '!'");
        return false;
    }

    Stmt* checkFail(const JumpExpr& node) {
        const SourceRange range = rangeOf(&node);
        const bool isAllowed = canFail(range, "fail");
        if (node.value == nullptr) {
            return nullptr;
        }
        const Type* wanted = isAllowed && !body.function->infersErrors && !body.function->result->isError()
                                 ? body.function->result->failure
                                 : nullptr;
        Expr* value = checkValue(node.value, wanted);
        if (!isAllowed || value->type->isError()) {
            return nullptr;
        }
        if (!value->type->is(TypeKind::Enum)) {
            error(value->range, "an error is an enum, not {}",
                  value->isUntyped ? describeLiteral(value) : quoted(value->type));
            return nullptr;
        }
        if (!passError(value->type, value->range)) {
            return nullptr;
        }
        Stmt* stmt = makeStmt(StmtKind::Fail, range);
        stmt->value = value;
        return stmt;
    }

    Stmt* checkLoopJump(const JumpExpr& node) {
        const SourceRange range = rangeOf(&node);
        const bool isBreak = node.jump == JumpKind::Break;
        const std::string_view word = isBreak ? "break" : "continue";
        for (size_t i = body.loops.size(); i-- > 0;) {
            Loop& loop = body.loops[i];
            if (node.label && loop.label != node.label.text) {
                continue;
            }
            if (loop.stmt == nullptr) {
                errorWithHint(range, std::format("'{}' cannot leave a compile-time loop", word), "use 'comptime if' to skip code");
                return nullptr;
            }
            if (static_cast<int>(i) < body.deferLoops) {
                error(range, "'{}' cannot leave a 'defer'", word);
                return nullptr;
            }
            if (isBreak) {
                loop.atBreak = loop.hasBreak ? common(loop.atBreak, body.present) : body.present;
                loop.hasBreak = true;
            }
            Stmt* stmt = makeStmt(isBreak ? StmtKind::Break : StmtKind::Continue, range);
            stmt->loop = loop.stmt;
            return stmt;
        }
        if (node.label) {
            error(rangeOf(node.label), "there is no loop named '{}' around this", node.label.text);
        } else {
            error(range, "'{}' is allowed only inside a loop", word);
        }
        return nullptr;
    }

    // ------------------------------------------------------------ conversions

    /// Gives a literal its type if nothing else decides it.
    Expr* settle(Expr* value) {
        if (!value->isUntyped) {
            return value;
        }
        if (value->natural != nullptr) {
            return coerce(value, value->natural);
        }
        if (value->kind == ExprKind::Float) {
            return coerce(value, types.float64);
        }
        if (value->type->is(TypeKind::Character)) {
            return coerce(value, value->integer->getActiveBits() <= 7 ? types.char8 : types.char32);
        }
        const unsigned needed = value->integer->getSignificantBits();
        if (needed > 64) {
            errorWithHint(value->range, "this number is too large for int64",
                          "write the type of the variable, such as uint64 or int128");
            return errorExpr(value->range);
        }
        return coerce(value, needed <= 32 ? types.int32 : types.int64);
    }

    static APSInt widened(const APSInt& value) { return APSInt(value.extend(literalBits), false); }

    /// `value` must have the width of a literal.
    static bool fits(const APSInt& value, const Type* type) {
        if (type->is(TypeKind::Character)) {
            if (value.isNegative()) {
                return false;
            }
            const uint64_t code = value.getActiveBits() > 32 ? UINT64_MAX : value.getZExtValue();
            const bool isSurrogate = code >= 0xD800 && code <= 0xDFFF;
            return type->bits == 8    ? code <= 0xFF
                   : type->bits == 16 ? code <= 0xFFFF
                                      : code <= 0x10FFFF && !isSurrogate;
        }
        return type->isSigned ? value.getSignificantBits() <= type->bits
                              : value.isNonNegative() && value.getActiveBits() <= type->bits;
    }

    Expr* typedInteger(const APSInt& value, const Type* type, SourceRange range) {
        const bool isUnsigned = !type->isSigned;
        return integerExpr(APSInt(value.extOrTrunc(type->bits), isUnsigned), type, range);
    }

    /// The lexer has checked the form of the digits.
    static APFloat parseReal(const std::string& digits, const llvm::fltSemantics& semantics) {
        APFloat value(semantics);
        llvm::Expected<APFloat::opStatus> status =
            value.convertFromString(digits, APFloat::rmNearestTiesToEven);
        if (!status) {
            llvm::consumeError(status.takeError());
        }
        return value;
    }

    Expr* coerceLiteral(Expr* value, const Type* type) {
        const SourceRange range = value->range;
        if (type->is(TypeKind::Parameter)) {
            if (value->type->is(TypeKind::Character) || !(value->kind == ExprKind::Float ? isReal(type) : isNumeric(type))) {
                return nullptr;
            }
            if (value->kind == ExprKind::Integer && (value->integer->isNegative() ? !isReal(type) : value->integer->getActiveBits() > 7)) {
                errorWithHint(range, std::format("not every type that {} can be holds this number", quoted(type)),
                              "numbers from 0 to 127 always fit; use 'cast' for others");
                return errorExpr(range);
            }
            return make(ExprKind::Unknown, type, range);
        }
        if (value->kind == ExprKind::Float) {
            if (!type->is(TypeKind::Float)) {
                return nullptr;
            }
            APFloat real = *value->real;
            if (!value->text.empty()) {
                // Rounds once, from the digits as written.
                std::string digits(value->text);
                std::erase(digits, '_');
                real = parseReal(digits, semanticsOf(type));
                if (value->real->isNegative()) {
                    real.changeSign();
                }
            } else {
                bool lost = false;
                real.convert(semanticsOf(type), APFloat::rmNearestTiesToEven, &lost);
            }
            if (!real.isFinite()) {
                error(range, "this number is too large for {}", quoted(type));
                return errorExpr(range);
            }
            return realExpr(real, type, range);
        }
        const bool isCharacter = value->type->is(TypeKind::Character);
        if (isCharacter ? !type->is(TypeKind::Character) : !type->isNumber()) {
            return nullptr;
        }
        const APSInt& number = *value->integer;
        if (type->is(TypeKind::Float)) {
            APFloat real(semanticsOf(type));
            real.convertFromAPInt(number, true, APFloat::rmNearestTiesToEven);
            APSInt back(literalBits, false);
            bool exact = false;
            real.convertToInteger(back, APFloat::rmTowardZero, &exact);
            if (!exact || back != number) {
                errorWithHint(range, std::format("{} cannot hold this number exactly", quoted(type)),
                              "write it with a decimal point to accept rounding");
                return errorExpr(range);
            }
            return realExpr(real, type, range);
        }
        // An escape such as '\xFF' may be any byte, but a real character beyond
        // ASCII takes several of them.
        const bool isEscape = value->text.starts_with("'\\x");
        if (!fits(number, type) || (isCharacter && type->bits == 8 && !isEscape && number.getActiveBits() > 7)) {
            llvm::SmallString<80> digits;
            number.toString(digits, 10);
            if (isCharacter) {
                error(range, "this character does not fit in one {}", toString(type));
            } else {
                error(range, "{} does not fit in {}", std::string_view(digits), quoted(type));
            }
            return errorExpr(range);
        }
        return typedInteger(number, type, range);
    }

    static bool widens(const Type* from, const Type* to) {
        if (from->is(TypeKind::Float) && to->is(TypeKind::Float)) {
            return from->bits < to->bits;
        }
        if (!from->is(TypeKind::Integer) || !to->is(TypeKind::Integer)) {
            return false;
        }
        // usize and isize count as between 32 and 64 bits wide, so that the same
        // code is valid on every target.
        const int least = to->isPointerSized ? 32 : to->bits;
        const int most = from->isPointerSized ? 64 : from->bits;
        if (from->isPointerSized && to->isPointerSized) {
            return false;
        }
        if (from->isSigned == to->isSigned) {
            return from->isPointerSized || to->isPointerSized ? most <= least : most < least;
        }
        return !from->isSigned && most < least;
    }

    /// Whether a pointer or slice becomes the other type by promising less.
    static bool relaxes(const Type* from, const Type* to) {
        if (from->isNullable() && to->isNullable()) {
            from = from->element;
            to = to->element;
        }
        if (from->kind != to->kind || (to->isMutable && !from->isMutable)) {
            return false;
        }
        return (from->is(TypeKind::InterfacePointer) && from->element == to->element) ||
               (from->is(TypeKind::Pointer) && (from->element == to->element || to->element->is(TypeKind::Void))) ||
               (from->is(TypeKind::Slice) && from->element == to->element);
    }

    /// Converts to a type where that needs no cast. Returns null if it does.
    Expr* tryCoerce(Expr* value, const Type* type) {
        const Type* from = value->type;
        if (type->isError() || from->isError()) {
            return errorExpr(value->range);
        }
        if (value->isUntyped) {
            if (type->is(TypeKind::Optional) || type->is(TypeKind::Result)) {
                Expr* inner = tryCoerce(value, type->element);
                return inner == nullptr || inner->kind == ExprKind::Error
                           ? inner
                           : convert(inner,
                                     type->is(TypeKind::Optional) ? Conversion::Wrap : Conversion::Succeed, type);
            }
            return coerceLiteral(value, type);
        }
        if (from == type) {
            return value;
        }
        if (value->kind == ExprKind::Null) {
            if (type->is(TypeKind::Optional)) {
                return make(ExprKind::Null, type, value->range);
            }
            if (!type->is(TypeKind::Result) || !type->element->is(TypeKind::Optional)) {
                return nullptr;
            }
        }
        if (from->is(TypeKind::Never)) {
            // Never gives a value, so any type will do.
            return make(ExprKind::Never, type, value->range, value);
        }
        if (value->kind == ExprKind::Integer && from->is(TypeKind::Integer) && widens(from, type)) {
            return typedInteger(widened(*value->integer), type, value->range);
        }
        if (widens(from, type)) {
            return convert(value, Conversion::Widen, type);
        }
        if (relaxes(from, type)) {
            return convert(value, Conversion::Relax, type);
        }
        if (from->is(TypeKind::Pointer) && type->is(TypeKind::InterfacePointer) &&
            (from->isMutable || !type->isMutable) && hasMethodsOf(from->element, *type->element->info)) {
            Expr* result = convert(value, Conversion::Implement, type);
            result->table = isAbstract(from) || isAbstract(type) ? nullptr : tableOf(from->element, type->element);
            return result;
        }
        if (from->is(TypeKind::Function) && type->is(TypeKind::Capturing) && from->element == type->element &&
            std::ranges::equal(from->parameters, type->parameters)) {
            return convert(value, Conversion::Capture, type);
        }
        // The elements of a list that is written out need a place of their own.
        if ((value->kind == ExprKind::Array || value->kind == ExprKind::Fill) && type->is(TypeKind::Slice) && !type->isMutable &&
            from->is(TypeKind::Array) && from->element == type->element && isCopyable(from->element)) {
            const bool isFixed = isConstant(value) && !hasUnknown(value);
            return make(ExprKind::ArraySlice, type, value->range,
                        isFixed ? globalValue(*makeGlobal("list", value), value->range) : temporary(value, "a list that is written here"));
        }
        // A string literal ends with a zero byte, so C can read it.
        if (value->kind == ExprKind::String && type->is(TypeKind::Pointer) && !type->isMutable &&
            type->element == types.char8) {
            Expr* text = make(ExprKind::String, type, value->range);
            text->text = value->text;
            return text;
        }
        if (type->is(TypeKind::Result) && !from->is(TypeKind::Void)) {
            if (Expr* inner = tryCoerce(value, type->element)) {
                return inner->kind == ExprKind::Error ? inner : convert(inner, Conversion::Succeed, type);
            }
        }
        if (type->is(TypeKind::Optional)) {
            if (Expr* inner = tryCoerce(value, type->element)) {
                return inner->kind == ExprKind::Error ? inner : convert(inner, Conversion::Wrap, type);
            }
        }
        return nullptr;
    }

    Expr* coerce(Expr* value, const Type* type) {
        if (Expr* result = tryCoerce(value, type)) {
            return result;
        }
        const Type* from = value->type;
        std::string found = value->isUntyped                   ? describeLiteral(value)
                            : value->kind == ExprKind::Null    ? "null"
                            : from->is(TypeKind::Void)         ? "nothing"
                                                               : withArticle(from);
        std::string hint;
        if (type == coreType("Format") && from->is(TypeKind::Slice) && from->element == types.char8) {
            hint = "write \"{name}\", or \"{(expression)}\"";
        } else if (from->is(TypeKind::Optional) && from->element == type) {
            hint = "it can be null; check it first, or use '\?\?'";
        } else if (from->is(TypeKind::Result)) {
            hint = "it can be an error; write 'try' before it or 'catch' after it";
        } else if (!value->isUntyped && castable(from, type)) {
            hint = std::format("write 'cast<{}>(...)' to convert it with a check", toString(type));
        } else if (from->is(TypeKind::Array) && type->is(TypeKind::Slice) && from->element == type->element) {
            hint = type->isMutable ? "write '&var name[..]'" : "write 'name[..]'";
        } else if (from->is(TypeKind::Pointer) && from->element->is(TypeKind::Array) && type->is(TypeKind::Slice) &&
                   from->element->element == type->element) {
            hint = type->isMutable ? "write '[..]' behind the name, as in '&var name[..]'" : "write 'name[..]'";
        } else if (toString(from) == toString(type)) {
            hint = "they have the same name, but are from different modules";
        } else if (from->is(TypeKind::Pointer) && type->is(TypeKind::InterfacePointer)) {
            const std::string_view name = type->element->name;
            hint = !hasMethodsOf(from->element, *type->element->info)
                       ? std::format("'{}' does not declare '{}'", toString(from->element), name)
                       : "this pointer is read-only";
        } else if (from->is(TypeKind::Capturing) && type->is(TypeKind::Function)) {
            hint = value->kind == ExprKind::Capture
                       ? std::format("it uses '{}' of the function around it, and only a 'capturing' type allows that",
                                     value->function->captures[0]->name)
                       : "it may use variables of the function that made it";
        } else if (type->is(TypeKind::Pointer) && type->element == from) {
            hint = type->isMutable ? "write '&var' before it" : "write '&' before it";
        }
        errorWithHint(value->range, std::format("expected {}, found {}", withArticle(type), found), hint);
        return errorExpr(value->range);
    }

    static std::string describeLiteral(const Expr* value) {
        return value->kind == ExprKind::Float                 ? "a number with a fraction"
               : value->type->is(TypeKind::Character) ? "a character"
                                                              : "a whole number";
    }

    bool castable(const Type* from, const Type* to) {
        if (from->is(TypeKind::Integer) && isPlainEnum(to)) {
            return true;
        }
        if (isPlainEnum(from) && to->is(TypeKind::Integer)) {
            return true;
        }
        if (from->isRow() && to->isRow() && from->length == to->length) {
            // An array and a vector have the same elements.
            return from->element == to->element || (from->is(TypeKind::Vector) && to->is(TypeKind::Vector) && castable(from->element, to->element));
        }
        const auto isPlain = [this](const Type* type) {
            return isNumeric(type) || type->is(TypeKind::Character);
        };
        return isPlain(from) && isPlain(to) && !(from->is(TypeKind::Character) && isNumeric(to) && !isIntegral(to)) &&
               !(isNumeric(from) && !isIntegral(from) && to->is(TypeKind::Character));
    }

    /// Brings two operands to one type, or reports that this is impossible.
    bool unify(Expr*& left, Expr*& right) {
        if (left->isUntyped && right->isUntyped) {
            // An integer literal next to a float literal becomes a float.
            if (left->kind != right->kind) {
                (left->kind == ExprKind::Float ? right : left) = asReal(left->kind == ExprKind::Float ? right : left);
            }
            if (left->type != right->type) {
                error(right->range, "a character and a number do not mix");
                return false;
            }
            left = settle(left);
            right = settle(right);
            // `0..3000000000` needs the wider of the two.
            if (left->type != right->type) {
                if (Expr* wider = tryCoerce(right, left->type)) {
                    right = wider;
                } else {
                    left = coerce(left, right->type);
                }
            }
            return left->kind != ExprKind::Error && right->kind != ExprKind::Error;
        }
        if (left->isUntyped) {
            left = coerce(left, right->type);
        } else if (right->isUntyped) {
            right = coerce(right, left->type);
        } else if (Expr* wider = tryCoerce(right, left->type)) {
            right = wider;
        } else if (Expr* other = tryCoerce(left, right->type)) {
            left = other;
        } else {
            std::string hint;
            if (left->type->is(TypeKind::Integer) && right->type->is(TypeKind::Integer)) {
                hint = "one is signed and the other is not, or neither holds every value of the other; "
                       "use 'cast'";
            } else if (castable(left->type, right->type)) {
                hint = "use 'cast' on one of them";
            }
            errorWithHint({left->range.begin, right->range.end},
                          std::format("{} and {} do not mix", quoted(left->type), quoted(right->type)), hint);
            return false;
        }
        return left->kind != ExprKind::Error && right->kind != ExprKind::Error;
    }

    Expr* asReal(Expr* integer) {
        APFloat real(APFloat::IEEEquad());
        real.convertFromAPInt(*integer->integer, true, APFloat::rmNearestTiesToEven);
        Expr* result = realExpr(real, types.float64, integer->range);
        result->isUntyped = true;
        return result;
    }

    // ------------------------------------------------------------ places

    static bool isPlace(const Expr* expr) {
        switch (expr->kind) {
        case ExprKind::Local:
        case ExprKind::Global:
        case ExprKind::Dereference:
        case ExprKind::SliceElement: return true;
        case ExprKind::Field:
        case ExprKind::Element: return isPlace(expr->a);
        default: return false;
        }
    }

    /// Like a place, but also the value of an optional that is not null here.
    static bool hasAddress(const Expr* expr) {
        return isPlace(expr) || (expr->kind == ExprKind::Convert && expr->conversion == Conversion::Unwrap &&
                                 !expr->a->type->isNullable() && hasAddress(expr->a));
    }

    /// Whether a place is in a packed struct whose layout is not known yet.
    static bool isInPacked(const Expr* place) {
        for (; place->kind == ExprKind::Field || place->kind == ExprKind::Element; place = place->a) {
            if (place->a->type->is(TypeKind::Struct) && place->a->type->structure->isPacked && isAbstract(place->a->type)) {
                return true;
            }
        }
        return false;
    }

    /// The alignment that a place is sure to have.
    uint64_t alignmentOf(const Expr* place) {
        const uint64_t natural = isAbstract(place->type) ? 1 : layoutOf(place->type).alignment;
        if (place->kind == ExprKind::Element) {
            return std::min(natural, alignmentOf(place->a));
        }
        if (place->kind != ExprKind::Field || !place->a->type->is(TypeKind::Struct)) {
            return natural;
        }
        if (isAbstract(place->a->type)) {
            return isInPacked(place) ? 1 : natural;
        }
        layoutOf(place->a->type);
        const uint64_t offset = place->a->type->structure->fields[place->index].offset;
        const uint64_t ofOffset = offset == 0 ? natural : offset & (~offset + 1);
        return std::min({natural, ofOffset, alignmentOf(place->a)});
    }

    bool isAlignedPlace(const Expr* place) {
        if (isAbstract(place->type)) {
            return !isInPacked(place); // It depends on what stands for the parameter.
        }
        return place->kind == ExprKind::Convert ||
               alignmentOf(place) >= layoutOf(place->type).alignment;
    }

    /// Reports a pointer into a packed struct. All pointers are aligned.
    bool requireAligned(const Expr* place) {
        if (const Field* field = bitFieldOf(place)) {
            errorWithHint(place->range, std::format("the bit-field '{}' has no address", field->name),
                          "copy it into a variable first");
            return false;
        }
        if (isAlignedPlace(place)) {
            return true;
        }
        errorWithHint(place->range, std::format("a pointer to {} must be aligned, and this place in a packed struct is not",
                                                quoted(place->type)),
                      "copy it into a variable first");
        return false;
    }

    /// Reports a known number that a bit-field cannot hold. The program checks
    /// all others when it runs.
    bool checkBits(const Field& field, const Expr* value) {
        if (field.bitCount == 0 || value->kind != ExprKind::Integer || fitsBits(*value->integer, field)) {
            return true;
        }
        error(value->range, "{} does not fit in the {} bits of '{}'", llvm::toString(*value->integer, 10), field.bitCount, field.name);
        return false;
    }

    /// Why a place cannot be changed, or an empty string if it can.
    static std::string whyImmutable(const Expr* place) {
        switch (place->kind) {
        case ExprKind::Local:
            return place->local->isMutable ? "" : std::format("'{}' is immutable", place->local->name);
        case ExprKind::Global:
            return place->global->isMutable ? "" : std::format("'{}' is immutable", place->global->name);
        case ExprKind::Dereference:
            return place->a->type->isMutable ? "" : "this pointer is read-only";
        case ExprKind::SliceElement: return place->a->type->isMutable ? "" : "this slice is read-only";
        case ExprKind::Field:
        case ExprKind::Element: return whyImmutable(place->a);
        default: return "this is a temporary value";
        }
    }

    bool requireMutable(const Expr* place, std::string_view action) {
        if (place->type->isError()) {
            return false;
        }
        const std::string reason = whyImmutable(place);
        const Expr* root = place;
        while (root->kind == ExprKind::Field || root->kind == ExprKind::Element) {
            root = root->a;
        }
        if (root->kind == ExprKind::Local && std::ranges::contains(body.locked, root->local)) {
            error(place->range, "cannot {} this: a pointer of this 'switch' points into '{}'", action,
                  root->local->name);
            return false;
        }
        if (reason.empty()) {
            return true;
        }
        std::string hint;
        if (root->kind == ExprKind::Local) {
            const bool isParameter = body.function != nullptr &&
                                     std::ranges::contains(body.function->parameters, root->local);
            hint = isParameter ? "copy it to a 'var' first" : "declare it with 'var'";
        } else if (root->kind == ExprKind::Global) {
            hint = "declare it with 'var'";
        } else if (root->kind == ExprKind::Dereference || root->kind == ExprKind::SliceElement) {
            hint = std::format("it would need the type '{}'",
                               toString(root->a->type->is(TypeKind::Pointer)
                                            ? types.pointer(root->a->type->element, true)
                                            : types.slice(root->a->type->element, true)));
        }
        errorWithHint(place->range, std::format("cannot {} this: {}", action, reason), hint);
        return false;
    }

    /// Checks an expression whose address or declared type matters.
    Expr* checkPlace(const Node* node) {
        const Symbol* symbol = nullptr;
        if (const auto* name = as<NameExpr>(node); name != nullptr && findLocal(name->name.text) == nullptr) {
            const auto found = symbols().find(name->name.text);
            symbol = found != symbols().end() ? &found->second : nullptr;
            if (symbol != nullptr && symbol->global != nullptr) {
                noteSymbol(name->name, *symbol, module);
            }
        } else if (const Outside outside = asOutside(node); outside.isOutside) {
            symbol = outside.symbol;
        }
        if (symbol != nullptr && symbol->global != nullptr) {
            // A constant is a value elsewhere, but here its address counts.
            Expr* value = globalValue(*symbol->global, rangeOf(node));
            if (value->kind != ExprKind::Error && value->kind != ExprKind::Global) {
                value = make(ExprKind::Global, symbol->global->type, rangeOf(node));
                value->global = symbol->global;
            }
            return value;
        }
        if (const auto* name = as<NameExpr>(node)) {
            if (const Local* local = findLocal(name->name.text); local != nullptr && local->constant != nullptr) {
                noteLocal(rangeOf(name->name), *local);
                Expr* value = make(ExprKind::Global, local->constant->type, rangeOf(node));
                value->global = local->constant;
                return value;
            }
        }
        Expr* value = checkValue(node, nullptr);
        return value->kind == ExprKind::Convert && value->conversion == Conversion::Unwrap ? value->a : value;
    }

    // ------------------------------------------------------------ expressions

    /// Checks an expression. `wanted` is the type the surrounding code would
    /// like, or null. It only helps to give literals a type: the result may
    /// have another type, and the caller must still call coerce.
    Expr* checkValue(const Node* node, const Type* wanted) {
        Expr* value = checkExpr(node, wanted);
        if (value->type->is(TypeKind::Never) && body.isReachable) {
            body.isReachable = false;
        }
        return value;
    }

    Expr* checkExpr(const Node* node, const Type* wanted) {
        const SourceRange range = rangeOf(node);
        // `?T` around a literal wants the same as T.
        while (wanted != nullptr && (wanted->is(TypeKind::Optional) || wanted->is(TypeKind::Result)) && node->kind != NodeKind::NameExpr) {
            wanted = wanted->element;
        }
        if (body.buildsType && wanted != nullptr && wanted->is(TypeKind::Type) &&
            (node->kind == NodeKind::NameExpr || node->kind == NodeKind::MemberExpr)) {
            if (const Type* type = asTypeName(node)) {
                return typeExpr(type, range);
            }
        }
        if (const auto* name = as<NameExpr>(node); name != nullptr && isSuggested(name->name)) {
            suggestNames(Suggestions::Place::Value, wanted);
        }
        switch (node->kind) {
        case NodeKind::ErrorNode: ++errorsFound; return errorExpr(range);
        case NodeKind::LiteralExpr:
            if (wanted != nullptr && wanted == coreType("Format") && isText(*as<LiteralExpr>(node))) {
                return checkFormat(*as<LiteralExpr>(node));
            }
            return checkLiteral(*as<LiteralExpr>(node));
        case NodeKind::StructExpr: return checkStructType(*as<StructExpr>(node));
        case NodeKind::NameExpr: return checkName(*as<NameExpr>(node));
        case NodeKind::SelfExpr:
            if (Local* self = findLocal("self")) {
                noteLocal(range, *self);
                if (!isUsable(self, range)) {
                    return errorExpr(range);
                }
                Expr* value = make(ExprKind::Local, self->type, range);
                value->local = self;
                return value;
            }
            error(range, "there is no 'self' here");
            return errorExpr(range);
        case NodeKind::MemberExpr: return checkMember(*as<MemberExpr>(node));
        case NodeKind::IndexExpr: return checkIndex(*as<IndexExpr>(node));
        case NodeKind::SliceExpr: return checkSlice(*as<SliceExpr>(node), false);
        case NodeKind::CallExpr: return checkCall(*as<CallExpr>(node), wanted);
        case NodeKind::UnaryExpr: return checkUnary(*as<UnaryExpr>(node), wanted);
        case NodeKind::BinaryExpr: return checkBinary(*as<BinaryExpr>(node), wanted);
        case NodeKind::IfExpr: return checkIfExpr(*as<IfExpr>(node), wanted);
        case NodeKind::ArrayLiteral: return checkArray(*as<ArrayLiteral>(node), wanted);
        case NodeKind::ArrayFill: return checkFill(*as<ArrayFill>(node), wanted);
        case NodeKind::StructLiteral: return checkStruct(*as<StructLiteral>(node));
        case NodeKind::JumpExpr: {
            Expr* expr = make(ExprKind::Jump, types.never, range);
            expr->jump = checkJump(*as<JumpExpr>(node));
            return expr->jump != nullptr ? expr : errorExpr(range);
        }
        case NodeKind::VariantExpr: return checkVariant(as<VariantExpr>(node)->name, wanted, nullptr, range);
        case NodeKind::CatchExpr: return checkCatch(*as<CatchExpr>(node), wanted);
        case NodeKind::SwitchExpr: return checkSwitch(*as<SwitchExpr>(node), wanted, false);
        case NodeKind::InlineFunction: return checkInlineFunction(*as<InlineFunction>(node));
        default: unsupported(node, "this is"); break;
        }
        return errorExpr(range);
    }

    /// The type whose generic parameters are known inside of a function.
    TypeInfo* typeAround(const Function& function) const {
        const auto context = inlineContexts.find(&function);
        return context != inlineContexts.end() ? context->second.type : function.owner;
    }

    std::string described(const Function& function) const {
        return inlineContexts.contains(&function) ? "this function" : std::format("'{}'", function.name);
    }

    /// Makes what is around an inline function known inside of it.
    void enterInlineContext(const Function& function) {
        if (const auto context = inlineContexts.find(&function); context != inlineContexts.end()) {
            body.locals = context->second.locals;
            body.outerLocals = body.locals.size();
            body.present = context->second.present;
            body.locked = context->second.locked;
        }
    }

    /// `int32(int32 x) { ... }` as a value.
    Expr* checkInlineFunction(const InlineFunction& node) {
        const SourceRange range = rangeOf(&node);
        FunctionDecl*& declaration = inlineDeclarations[&node];
        if (declaration == nullptr) {
            declaration = program.arena.create<FunctionDecl>();
            declaration->firstToken = node.firstToken;
            declaration->endToken = node.endToken;
            declaration->name = {"inline function", node.firstToken};
            declaration->result = node.result;
            declaration->parameters = node.parameters;
            declaration->body = node.body;
        }
        Function& function = *declareFunction(*declaration, nullptr, false);
        const Function* const outer = body.function;
        function.linkName = std::format("{}.inline{}", outer != nullptr ? outer->linkName : module->name, range.begin);
        if (currentArguments != nullptr) {
            function.arguments = *currentArguments;
        }
        InlineContext& context = inlineContexts[&function];
        context = {currentType, body.locals, body.present, body.locked, {}};
        function.isAbstract = (outer != nullptr && outer->isAbstract) || (currentType != nullptr && currentType->isAbstract);
        function.isIdentity = outer != nullptr && outer->isIdentity;
        resolveSignature(function);
        for (size_t i = 0; i < function.parameters.size(); ++i) {
            const Local* parameter = function.parameters[i];
            if (parameter->name != "_" && findLocal(parameter->name) != nullptr) {
                error(parameter->range, "'{}' is already declared around this function", parameter->name);
            }
        }
        // While the types around it are known.
        checkBody(function);
        // The function around this one may have to capture them first.
        for (const auto& [local, place] : context.captures) {
            if (!isUsable(local, place)) {
                return errorExpr(range);
            }
            function.captures.push_back(local);
        }
        Expr* value = functionValue(function, range, false);
        if (value->kind == ExprKind::Function && !function.captures.empty()) {
            value->kind = ExprKind::Capture;
            value->type = types.function(function.type->element, {function.type->parameters.begin(), function.type->parameters.end()}, true);
        }
        return value;
    }

    /// `.Name` or `.Name(...)` as a value of an enum. `type` may be null.
    Expr* checkVariant(const Name& name, const Type* type, const CallExpr* call, SourceRange range) {
        const auto checkData = [&] {
            for (const Node* argument : call != nullptr ? call->arguments : List<Node*>()) {
                checkValue(argument, nullptr);
            }
            return errorExpr(range);
        };
        if (isSuggested(name)) {
            suggestVariants(type);
        }
        if (!name || (type != nullptr && type->isError())) {
            return checkData();
        }
        if (type == nullptr || !type->is(TypeKind::Enum)) {
            if (type != nullptr) {
                error(range, "expected {}, found the value '.{}' of an enum", withArticle(type), name.text);
            } else {
                errorWithHint(range, std::format("the enum of '.{}' is not known here", name.text),
                              std::format("write its name, as in 'Color.{}'", name.text));
            }
            return checkData();
        }
        resolveEnum(*type->enumeration);
        const int index = findVariant(*type->enumeration, name);
        if (index < 0) {
            return checkData();
        }
        const Variant& variant = type->enumeration->variants[static_cast<size_t>(index)];
        const size_t given = call != nullptr ? call->arguments.size() : 0;
        if (given != variant.payload.size() || (call != nullptr && given == 0)) {
            if (variant.payload.empty()) {
                errorWithHint(range, std::format("'{}' has no data", name.text), "leave out the parentheses");
            } else {
                error(range, "'{}' has {} value{} of data, and {} are given", name.text, variant.payload.size(),
                      variant.payload.size() == 1 ? "" : "s", given);
            }
            return checkData();
        }
        std::vector<Expr*> items;
        bool good = true;
        for (size_t i = 0; i < given; ++i) {
            Expr* item = coerce(checkValue(call->arguments[i], variant.payload[i]), variant.payload[i]);
            good &= item->kind != ExprKind::Error;
            items.push_back(item);
        }
        if (!good) {
            return errorExpr(range);
        }
        Expr* value = make(ExprKind::Variant, type, range);
        value->index = static_cast<uint64_t>(index);
        value->items = program.arena.copy(items);
        return value;
    }

    /// The place of a variant in an enum, or -1 after reporting an error.
    int findVariant(const EnumInfo& info, const Name& name) {
        int found = -1;
        for (size_t i = 0; i < info.variants.size(); ++i) {
            if (info.variants[i].name != name.text) {
                continue;
            }
            if (found >= 0) {
                error(rangeOf(name), "'{}' is an error of more than one enum here", name.text);
                return -1;
            }
            found = static_cast<int>(i);
        }
        if (found < 0) {
            error(rangeOf(name), "'{}' has no value '{}'", info.name, name.text);
        } else {
            noteVariant(name, info.variants[static_cast<size_t>(found)]);
        }
        return found;
    }

    Expr* checkTry(const UnaryExpr& node, const Type* wanted) {
        const SourceRange range = rangeOf(&node);
        const bool isAllowed = canFail(range, "try");
        Expr* value = checkValue(node.operand, wanted);
        if (value->type->isError() || !isAllowed) {
            return errorExpr(range);
        }
        if (!value->type->is(TypeKind::Result)) {
            errorWithHint(range, "this cannot fail", "leave out 'try'");
            return errorExpr(range);
        }
        if (!passError(value->type->failure, range)) {
            return errorExpr(range);
        }
        return make(ExprKind::Try, value->type->element, range, value);
    }

    Expr* checkCatch(const CatchExpr& node, const Type* wanted) {
        const SourceRange range = rangeOf(&node);
        Expr* value = settle(checkValue(node.value, wanted));
        const Type* type = value->type;
        const bool isResult = type->is(TypeKind::Result);
        if (!isResult && !type->isError()) {
            error(value->range, "this cannot fail, so there is nothing to catch");
        }
        const Type* success = isResult ? type->element : types.error;
        Expr* result = make(ExprKind::Catch, success, range, value);
        const size_t scope = body.locals.size();
        const Block* block = as<Block>(node.fallback);
        checkBranches({}, [] {}, [&] {
            result->local = declareLocal(node.error, isResult ? type->failure : types.error, false);
            if (block == nullptr) {
                result->b = checkValue(node.fallback, isResult ? success : nullptr);
                return;
            }
            result->body = checkBlock(*block);
            if (body.isReachable && isResult && !success->is(TypeKind::Void) && !success->isError()) {
                errorWithHint(rangeOf(node.fallback), "this block must not reach its end, because a value is needed",
                              "leave it with 'return', 'fail', 'break' or 'continue'");
            }
        });
        body.locals.resize(scope);
        if (!isResult || success->isError()) {
            return errorExpr(range);
        }
        if (result->b != nullptr) {
            const bool isNothing = success->is(TypeKind::Void) &&
                                   (result->b->type->is(TypeKind::Void) || result->b->type->is(TypeKind::Never));
            if (!isNothing) {
                result->b = coerce(result->b, success);
            }
            if (result->b->kind == ExprKind::Error) {
                return errorExpr(range);
            }
        }
        return result;
    }

    // ------------------------------------------------------------ switch

    /// Keeps track of the numbers that earlier cases match.
    class Coverage {
    public:
        /// Returns false if all of them were matched before.
        bool add(const APSInt& low, const APSInt& high) {
            if (isCovered(low, high)) {
                return false;
            }
            APSInt first = low;
            APSInt last = high;
            // Joins every range that overlaps or touches the new one.
            std::erase_if(ranges, [&](const std::pair<APSInt, APSInt>& range) {
                if (range.first > next(last) || first > next(range.second)) {
                    return false;
                }
                first = std::min(first, range.first);
                last = std::max(last, range.second);
                return true;
            });
            ranges.emplace_back(first, last);
            return true;
        }
        bool isCovered(const APSInt& low, const APSInt& high) const {
            return std::ranges::any_of(ranges, [&](const auto& range) {
                return range.first <= low && high <= range.second;
            });
        }

    private:
        std::vector<std::pair<APSInt, APSInt>> ranges;

        static APSInt next(APSInt value) { return ++value; }
    };

    struct SwitchState {
        const Type* type;    ///< Of the subject.
        Coverage coverage;
        std::vector<std::string_view> texts;
        std::vector<bool> variants;
        bool hasElse = false;
    };

    Expr* checkSwitch(const SwitchExpr& node, const Type* wanted, bool isStatement) {
        const SourceRange range = rangeOf(&node);
        const bool byAddress = std::ranges::any_of(node.arms, [](const SwitchArm& arm) {
            return std::ranges::any_of(arm.patterns, [](const Pattern& pattern) {
                return std::ranges::any_of(pattern.bindings, [](const Binding& binding) {
                    return binding.kind != BindingKind::Value;
                });
            });
        });
        Expr* subject = settle(byAddress ? checkPlace(node.subject) : checkValue(node.subject, nullptr));
        SwitchState state{subject->type, {}, {}, {}};
        const Type* type = subject->type;
        const bool isNumber = type->is(TypeKind::Integer) || type->is(TypeKind::Character) || type->is(TypeKind::Bool);
        if (type->is(TypeKind::Enum)) {
            resolveEnum(*type->enumeration);
            state.variants.resize(type->enumeration->variants.size());
        } else if (!isNumber && type != types.string && !type->isError()) {
            errorWithHint(subject->range, std::format("a 'switch' does not work on {}", quoted(type)),
                          type->is(TypeKind::Optional) ? "it can be null; check it first, or use '\?\?'" : "");
            state.type = types.error;
        }
        if (type->is(TypeKind::Character) && type->bits == 32) {
            state.coverage.add(literal(0xD800), literal(0xDFFF)); // No characters.
        }
        if (byAddress && !type->isError() && !isPlace(subject)) {
            error(subject->range, "this is a temporary value, so a case cannot point into it");
            state.type = types.error;
        }

        std::vector<SwitchBranch> branches;
        const Facts before = body.present;
        const bool reachable = body.isReachable;
        bool anyReachable = false;
        Facts after;
        for (const SwitchArm& arm : node.arms) {
            body.present = before;
            body.isReachable = reachable;
            branches.push_back(checkArm(arm, state, subject, wanted, isStatement));
            if (body.isReachable) {
                after = anyReachable ? common(after, body.present) : body.present;
                anyReachable = true;
            }
        }
        checkCoverage(state, range);
        body.present = anyReachable ? after : before;
        // The caller sees the type 'never' if no arm reaches its end.
        body.isReachable = reachable;
        const Type* result = anyReachable || !reachable ? types.voidType : types.never;
        if (!isStatement) {
            result = joinArms(branches, wanted, range);
        }
        const bool isBroken = std::ranges::any_of(branches, [](const SwitchBranch& branch) {
            return branch.value != nullptr && branch.value->type->isError();
        });
        if (isBroken || state.type->isError() || result->isError()) {
            body.isReachable = reachable && (anyReachable || branches.empty());
            return errorExpr(range);
        }
        Expr* expr = make(ExprKind::Switch, result, range, subject);
        expr->branches = program.arena.copy(branches);
        expr->byAddress = byAddress;
        return expr;
    }

    static APSInt literal(uint64_t value) { return APSInt(APInt(literalBits, value), false); }

    SwitchBranch checkArm(const SwitchArm& arm, SwitchState& state, const Expr* subject, const Type* wanted,
                          bool isStatement) {
        SwitchBranch branch;
        std::vector<SwitchCase> cases;
        std::vector<SwitchBinding> bindings;
        const size_t scope = body.locals.size();
        const size_t lockCount = body.locked.size();
        for (const Pattern& pattern : arm.patterns) {
            if (state.hasElse) {
                error(patternRange(pattern, arm), "this case can never match, because it comes after 'else'");
            }
            if (pattern.kind == Pattern::Kind::Else) {
                state.hasElse = true;
                continue;
            }
            if (!pattern.bindings.empty() && arm.patterns.size() > 1) {
                error(rangeOf(pattern.variant), "a case with names for its data must be the only one of its arm");
            }
            checkPattern(pattern, arm, state, subject, cases, bindings);
        }
        branch.cases = program.arena.copy(cases);
        branch.bindings = program.arena.copy(bindings);
        if (const auto* block = as<Block>(arm.body)) {
            branch.body = checkBlock(*block);
            if (!isStatement && body.isReachable) {
                errorWithHint(rangeOf(block), "this block must not reach its end, because a value is needed",
                              "leave it with 'return', 'fail', 'break' or 'continue'");
            }
        } else {
            branch.value = checkValue(arm.body, isStatement ? nullptr : wanted);
            const Type* type = branch.value->type;
            if (isStatement && !type->isError() && !type->is(TypeKind::Void) && !type->is(TypeKind::Never)) {
                errorWithHint(rangeOf(arm.body),
                              type->is(TypeKind::Result) ? "this can fail, and its error is not handled"
                                                         : "this value is not used",
                              type->is(TypeKind::Result) ? "write 'try' before it" : "");
                branch.value = errorExpr(rangeOf(arm.body));
            }
        }
        body.locals.resize(scope);
        body.locked.resize(lockCount);
        return branch;
    }

    SourceRange patternRange(const Pattern& pattern, const SwitchArm& arm) const {
        return pattern.low != nullptr ? rangeOf(pattern.low)
               : pattern.variant      ? rangeOf(pattern.variant)
                                      : rangeOf(arm.body);
    }

    void checkPattern(const Pattern& pattern, const SwitchArm& arm, SwitchState& state, const Expr* subject,
                      std::vector<SwitchCase>& cases, std::vector<SwitchBinding>& bindings) {
        const Type* type = state.type;
        const SourceRange range = patternRange(pattern, arm);
        if (pattern.kind == Pattern::Kind::Variant) {
            int index = -1;
            if (isSuggested(pattern.variant)) {
                suggestVariants(type);
            }
            if (type->is(TypeKind::Enum) && pattern.variant) {
                index = findVariant(*type->enumeration, pattern.variant);
            } else if (!type->isError() && pattern.variant) {
                error(range, "'.{}' is a value of an enum, and this switches on {}", pattern.variant.text,
                      withArticle(type));
            }
            if (index >= 0) {
                addVariant(static_cast<size_t>(index), range, state, cases);
            }
            bindData(pattern, index, state, subject, bindings);
            return;
        }
        const Type* wanted = type->isError() ? nullptr : type;
        Expr* low = checkConstant(pattern.low, wanted, "a case");
        Expr* high = pattern.high != nullptr ? checkConstant(pattern.high, wanted, "a case") : low;
        if (type->isError() || low->kind == ExprKind::Error || high->kind == ExprKind::Error ||
            low->kind == ExprKind::Unknown || high->kind == ExprKind::Unknown) {
            return;
        }
        if (type == types.string) {
            if (pattern.high != nullptr) {
                error(range, "strings have no ranges");
            } else if (std::ranges::contains(state.texts, low->text)) {
                error(range, "this case can never match, because an earlier one does");
            }
            state.texts.push_back(low->text);
            cases.push_back({nullptr, nullptr, low});
            return;
        }
        if (low->kind == ExprKind::Variant) {
            if (pattern.high != nullptr) {
                error(range, "enums have no ranges");
                return;
            }
            addVariant(static_cast<size_t>(low->index), range, state, cases);
            return;
        }
        if (*low->integer > *high->integer) {
            error(range, "this range is empty");
            return;
        }
        if (!state.coverage.add(widened(*low->integer), widened(*high->integer))) {
            error(range, "this case can never match, because earlier ones do");
        }
        cases.push_back({low->integer, high->integer, nullptr});
    }

    void addVariant(size_t index, SourceRange range, SwitchState& state, std::vector<SwitchCase>& cases) {
        if (state.variants[index]) {
            error(range, "this case can never match, because an earlier one does");
        }
        state.variants[index] = true;
        const APSInt* value = state.type->enumeration->variants[index].value;
        cases.push_back({value, value, nullptr});
    }

    /// Declares the names that a case gives to the data of a variant.
    void bindData(const Pattern& pattern, int index, SwitchState& state, const Expr* subject,
                  std::vector<SwitchBinding>& bindings) {
        const List<const Type*> payload =
            index >= 0 ? state.type->enumeration->variants[static_cast<size_t>(index)].payload : List<const Type*>();
        if (index >= 0 && !pattern.bindings.empty() && pattern.bindings.size() != payload.size()) {
            error(rangeOf(pattern.variant), "'{}' has {} value{} of data, and {} are named here",
                  pattern.variant.text, payload.size(), payload.size() == 1 ? "" : "s", pattern.bindings.size());
            index = -1;
        }
        for (size_t i = 0; i < pattern.bindings.size(); ++i) {
            const Binding& binding = pattern.bindings[i];
            const bool byPointer = binding.kind != BindingKind::Value;
            const bool isMutable = binding.kind == BindingKind::MutablePointer;
            const Type* type = index >= 0 ? payload[i] : types.error;
            if (byPointer && index >= 0) {
                if (isMutable && !requireMutable(subject, "point into")) {
                    type = types.error;
                }
                type = types.pointer(type, isMutable);
            }
            Local* local = declareLocal(binding.name, type, false);
            if (index >= 0 && binding.name.text != "_") {
                bindings.push_back({local, static_cast<uint32_t>(index), static_cast<uint32_t>(i), byPointer});
            }
        }
        const bool pointsIntoIt = std::ranges::any_of(
            pattern.bindings, [](const Binding& binding) { return binding.kind != BindingKind::Value; });
        const Expr* root = subject;
        while (root->kind == ExprKind::Field || root->kind == ExprKind::Element) {
            root = root->a;
        }
        if (pointsIntoIt && root->kind == ExprKind::Local) {
            body.locked.push_back(root->local);
        }
    }

    /// The simplest value of a type, as it can be written.
    static std::string emptyValue(const Type* type) {
        switch (type->kind) {
        case TypeKind::Integer: return "0";
        case TypeKind::Float: return "0";
        case TypeKind::Bool: return "false";
        case TypeKind::Character: return "'\\0'";
        case TypeKind::Optional: return "null";
        case TypeKind::Slice: return type->element != nullptr && type->element->is(TypeKind::Character) ? "\"\"" : "[]";
        case TypeKind::Enum: return type->enumeration->variants.empty() ? "" : std::format(".{}", type->enumeration->variants[0].name);
        case TypeKind::Struct: return toString(type) + " {}";
        default: return "null";
        }
    }

    void checkCoverage(const SwitchState& state, SourceRange range) {
        const Type* type = state.type;
        if (type->isError()) {
            return;
        }
        const SourceRange word{range.begin, range.begin + 6}; // `switch`
        if (type->is(TypeKind::Enum)) {
            std::string names;
            std::vector<std::string> missing;
            size_t count = 0;
            for (size_t i = 0; i < state.variants.size(); ++i) {
                if (state.variants[i]) {
                    continue;
                }
                const Variant& variant = type->enumeration->variants[i];
                if (noted != nullptr && !state.hasElse) {
                    std::string bindings;
                    for (size_t k = 0; k < variant.payload.size(); ++k) {
                        bindings += variant.payload.size() == 1 ? "value" : std::format("{}value{}", k == 0 ? "" : ", ", k + 1);
                    }
                    missing.push_back(std::format(".{}{} => {{}}", variant.name, bindings.empty() ? "" : "(" + bindings + ")"));
                }
                if (++count <= 3) {
                    names += std::format("{}'.{}'", names.empty() ? "" : ", ", variant.name);
                }
            }
            if (count == 0 && state.hasElse && !state.variants.empty()) {
                error(word, "the 'else' can never match, because every value has a case");
            } else if (count > 0 && !state.hasElse) {
                if (noted != nullptr) {
                    noted->missing[{module, word.begin}] = std::move(missing);
                }
                errorWithHint(word, std::format("this 'switch' has no case for {}{}", names, count > 3 ? " and more" : ""),
                              "add the cases, or 'else'");
            }
            return;
        }
        bool isComplete = false;
        if (type != types.string) {
            const unsigned bits = type->is(TypeKind::Bool) ? 1u : type->bits;
            const bool isUnicode = type->is(TypeKind::Character) && bits == 32;
            const APInt largest = isUnicode         ? APInt(literalBits, 0x10FFFF)
                                  : type->isSigned ? APInt::getSignedMaxValue(bits).sext(literalBits)
                                                    : APInt::getMaxValue(bits).zext(literalBits);
            const APInt smallest = type->isSigned ? APInt::getSignedMinValue(bits).sext(literalBits)
                                                  : APInt(literalBits, 0);
            isComplete = state.coverage.isCovered(APSInt(smallest, false), APSInt(largest, false));
        }
        if (isComplete && state.hasElse) {
            error(word, "the 'else' can never match, because every value has a case");
        } else if (!isComplete && !state.hasElse) {
            errorWithHint(word, std::format("this 'switch' does not cover every {}", toString(type)), "add 'else'");
        }
    }

    /// Gives all arms that have a value one type.
    const Type* joinArms(List<SwitchBranch> branches, const Type* wanted, SourceRange range) {
        std::vector<Expr**> values;
        for (SwitchBranch& branch : branches) {
            if (branch.value == nullptr || branch.value->type->is(TypeKind::Never)) {
                continue;
            }
            if (branch.value->type->isError()) {
                return types.error;
            }
            if (branch.value->type->is(TypeKind::Void)) {
                error(branch.value->range, "this gives no value, and one is needed");
                return types.error;
            }
            values.push_back(&branch.value);
        }
        if (values.empty()) {
            return types.never;
        }
        const auto canBecome = [&](Expr* value, const Type* type) {
            const size_t before = module->diagnostics.all().size();
            const Expr* result = value->isUntyped ? value : tryCoerce(value, type);
            return result != nullptr && module->diagnostics.all().size() == before;
        };
        const Type* type = wanted;
        const bool allFit = type != nullptr && std::ranges::all_of(values, [&](Expr** value) {
            return (*value)->isUntyped || canBecome(*value, type);
        });
        if (!allFit) {
            type = nullptr;
            bool hasNull = false;
            for (Expr** value : values) {
                if ((*value)->kind == ExprKind::Null) {
                    hasNull = true;
                } else if (!(*value)->isUntyped && (type == nullptr || !canBecome(*value, type))) {
                    type = (*value)->type;
                }
            }
            for (Expr** value : values) {
                if (type == nullptr && (*value)->isUntyped) {
                    type = settle(*value)->type;
                }
            }
            if (type == nullptr) {
                error(range, "the type of 'null' is not known here");
                return types.error;
            }
            if (hasNull && !type->is(TypeKind::Optional)) {
                type = types.optional(type);
            }
        }
        for (Expr** value : values) {
            *value = coerce(*value, type);
            if ((*value)->kind == ExprKind::Error) {
                return types.error;
            }
        }
        return type;
    }

    Expr* checkLiteral(const LiteralExpr& node) {
        const SourceRange range = rangeOf(&node);
        const std::string_view text = module->file->text(range);
        switch (node.literal) {
        case TokenKind::True: return booleanExpr(true, range);
        case TokenKind::False: return booleanExpr(false, range);
        case TokenKind::Null: return make(ExprKind::Null, types.optional(types.voidType), range);
        case TokenKind::Integer: {
            std::string digits(text);
            std::erase(digits, '_');
            uint8_t base = 10;
            if (digits.size() > 1 && digits[0] == '0') {
                base = digits[1] == 'x' ? 16 : digits[1] == 'b' ? 2 : digits[1] == 'o' ? 8 : 10;
                digits.erase(0, base == 10 ? 0 : 2);
            }
            APInt value;
            if (digits.empty() || llvm::StringRef(digits).getAsInteger(base, value) ||
                value.getActiveBits() > 128) {
                error(range, "no integer type can hold this number");
                return errorExpr(range);
            }
            Expr* expr = integerExpr(APSInt(value.zextOrTrunc(literalBits), false), types.int32, range);
            expr->isUntyped = true;
            return expr;
        }
        case TokenKind::Float: {
            std::string digits(text);
            std::erase(digits, '_');
            const APFloat value = parseReal(digits, APFloat::IEEEquad());
            Expr* expr = realExpr(value, types.float64, range);
            expr->text = text;
            expr->isUntyped = true;
            return expr;
        }
        case TokenKind::Character: {
            const std::string bytes = unescape(text.substr(1, text.size() - 2));
            uint32_t code = static_cast<unsigned char>(bytes[0]);
            if (!text.starts_with("'\\x") && code >= 0x80) {
                const int extra = code >= 0xF0 ? 3 : code >= 0xE0 ? 2 : 1;
                code &= 0x3Fu >> extra;
                for (int i = 1; i <= extra; ++i) {
                    code = code << 6 | (static_cast<unsigned char>(bytes[static_cast<size_t>(i)]) & 0x3Fu);
                }
            }
            Expr* expr = integerExpr(APSInt(APInt(literalBits, code), false), types.char32, range);
            expr->text = text;
            expr->isUntyped = true;
            return expr;
        }
        default: {
            Expr* expr = make(ExprKind::String, types.string, range);
            const bool isRaw = node.literal == TokenKind::RawString;
            expr->text = program.texts.emplace_back(isRaw ? std::string(text.substr(3, text.size() - 6))
                                                          : unescape(text.substr(1, text.size() - 2)));
            return expr;
        }
        }
    }

    /// Replaces the escapes of a literal. The lexer has checked that they are valid.
    static std::string unescape(std::string_view text) {
        std::string out;
        for (size_t i = 0; i < text.size(); ++i) {
            if (text[i] != '\\') {
                out += text[i];
                continue;
            }
            const char kind = text[++i];
            switch (kind) {
            case 'n': out += '\n'; break;
            case 'r': out += '\r'; break;
            case 't': out += '\t'; break;
            case '0': out += '\0'; break;
            case 'x':
                out += static_cast<char>(std::stoi(std::string(text.substr(i + 1, 2)), nullptr, 16));
                i += 2;
                break;
            case 'u': {
                const size_t end = text.find('}', i);
                appendUtf8(out, static_cast<uint32_t>(
                                    std::stoul(std::string(text.substr(i + 2, end - i - 2)), nullptr, 16)));
                i = end;
                break;
            }
            default: out += kind; break;
            }
        }
        return out;
    }
    static void appendUtf8(std::string& out, uint32_t code) {
        if (code < 0x80) {
            out += static_cast<char>(code);
        } else if (code < 0x800) {
            out += static_cast<char>(0xC0 | code >> 6);
            out += static_cast<char>(0x80 | (code & 0x3F));
        } else if (code < 0x10000) {
            out += static_cast<char>(0xE0 | code >> 12);
            out += static_cast<char>(0x80 | (code >> 6 & 0x3F));
            out += static_cast<char>(0x80 | (code & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | code >> 18);
            out += static_cast<char>(0x80 | (code >> 12 & 0x3F));
            out += static_cast<char>(0x80 | (code >> 6 & 0x3F));
            out += static_cast<char>(0x80 | (code & 0x3F));
        }
    }

    // ------------------------------------------------------------ text with values

    static bool isText(const LiteralExpr& node) {
        return node.literal == TokenKind::String || node.literal == TokenKind::RawString;
    }

    /// What stands between the braces of a text, or the text between them.
    struct TextPiece {
        std::string text{};
        const Node* value = nullptr;
        SourceRange range{}; ///< With the braces.
        uint64_t alignment = 0; ///< In the order of the enum of `core.cru`.
        uint64_t notation = 0;
        uint32_t width = 0;
        int32_t precision = -1;
    };
    struct TextPieces {
        std::vector<TextPiece> all;
        bool isBroken = false;
    };
    std::unordered_map<const Node*, TextPieces> textPieces;

    /// Reads a text with values. The same one may be checked several times.
    const TextPieces& piecesOf(const LiteralExpr& node) {
        const auto [known, isNew] = textPieces.try_emplace(&node);
        TextPieces& pieces = known->second;
        if (!isNew) {
            return pieces;
        }
        const SourceRange whole = rangeOf(&node);
        const std::string_view source = module->file->text();
        const bool isRaw = node.literal == TokenKind::RawString;
        uint32_t at = whole.begin + (isRaw ? 3 : 1);
        const uint32_t end = whole.end - (isRaw ? 3 : 1);
        std::string text;
        const auto finishText = [&] {
            if (!text.empty()) {
                pieces.all.push_back({.text = isRaw ? text : unescape(text)});
                text.clear();
            }
        };
        const auto fail = [&](SourceRange range, std::string message, std::string hint) {
            errorWithHint(range, std::move(message), std::move(hint));
            pieces.isBroken = true;
        };
        while (at < end && !pieces.isBroken) {
            const char c = source[at];
            if (c == '\\' && !isRaw) {
                // The braces of '\u{...}' are not for a value.
                const uint32_t next = source[at + 1] == 'u' ? static_cast<uint32_t>(source.find('}', at)) + 1 : at + 2;
                text += source.substr(at, next - at);
                at = next;
                continue;
            }
            if ((c == '{' || c == '}') && at + 1 < end && source[at + 1] == c) {
                text += c;
                at += 2;
                continue;
            }
            if (c == '}') {
                fail({at, at + 1}, "this '}' has no '{' before it", "write '}}' for a brace in the text");
            } else if (c == '{') {
                finishText();
                at = readValue(at, end, pieces, fail);
            } else {
                text += c;
                ++at;
            }
        }
        finishText();
        return pieces;
    }

    /// Reads '{value:options}' and returns where the text goes on.
    template <typename Fail>
    uint32_t readValue(uint32_t begin, uint32_t end, TextPieces& pieces, const Fail& fail) {
        Diagnostics& diagnostics = module->diagnostics;
        std::vector<Token>& tokens = module->tree.source.tokens;
        const auto first = static_cast<uint32_t>(tokens.size());
        const size_t errorCount = diagnostics.count();
        const auto failedBefore = [&] {
            if (diagnostics.count() == errorCount) {
                return false;
            }
            ++errorsFound;
            return pieces.isBroken = true;
        };
        uint32_t at = lexInText(*module->file, diagnostics, begin + 1, end, tokens);
        if (failedBefore()) {
            return end;
        }
        if (at == end) {
            fail({begin, begin + 1}, "this '{' has no '}' after it", "write '{{' for a brace in the text");
            return end;
        }
        if (tokens[first].range.begin == at) {
            fail({begin, at + 1}, "there is no value in these braces", "write '{{' for a brace in the text");
            return end;
        }
        TextPiece piece{.value = parseInText(*module->file, diagnostics, module->tree, first)};
        if (failedBefore()) {
            return end;
        }
        const std::string_view source = module->file->text();
        if (source[at] == ':') {
            const uint32_t options = ++at;
            const auto isAt = [&](std::string_view letters) { return at < end && letters.contains(source[at]); };
            const auto number = [&] {
                uint32_t value = 0;
                for (; isAt("0123456789"); ++at) {
                    value = std::min(value * 10 + static_cast<uint32_t>(source[at] - '0'), 100'000u);
                }
                return value;
            };
            if (isAt("<^>")) {
                piece.alignment = 1 + std::string_view("<^>").find(source[at++]);
            }
            const uint32_t widthStart = at;
            piece.width = number();
            if (piece.width > maxTextWidth) {
                fail({widthStart, at}, std::format("this width is more than {}", maxTextWidth), "");
                return end;
            }
            if (isAt(".")) {
                const uint32_t start = ++at;
                piece.precision = static_cast<int32_t>(number());
                if (at == start) {
                    fail({start - 1, at}, "a number must follow this '.'", "it says how many digits come after the point");
                    return end;
                }
                if (piece.precision > maxPrecision) {
                    fail({start, at}, std::format("this precision is more than {}", maxPrecision), "");
                    return end;
                }
            }
            if (isAt("xbe")) {
                piece.notation = 1 + std::string_view("xbe").find(source[at++]);
            }
            if (!isAt("}")) {
                const size_t close = source.find('}', at);
                fail({options, close < end ? static_cast<uint32_t>(close) : end}, "these are no options for a value in a text",
                     "they are '<', '^' or '>', then a width, then '.' and a precision, then 'x', 'b' or 'e'");
                return end;
            }
            if (at == options) {
                fail({options - 1, at}, "there are no options after this ':'", "remove it");
                return end;
            }
        }
        piece.range = {begin, at + 1};
        pieces.all.push_back(std::move(piece));
        return at + 1;
    }
    static constexpr uint32_t maxTextWidth = 10'000;
    static constexpr int32_t maxPrecision = 800; ///< `core.cru` has space for as many.

    /// A text where a `Format` is wanted.
    Expr* checkFormat(const LiteralExpr& node) {
        const SourceRange range = rangeOf(&node);
        // A copy, because checking the values can lead to more texts.
        const TextPieces pieces = piecesOf(node);
        if (pieces.isBroken) {
            return errorExpr(range);
        }
        const Type* partType = coreType("FormatPart");
        resolveEnum(*partType->enumeration);
        std::vector<Expr*> parts;
        bool isGood = true;
        bool isConstant = true;
        for (const TextPiece& piece : pieces.all) {
            if (piece.value == nullptr) {
                parts.push_back(partExpr("Text", {textExpr(piece.text, types.string, range)}, range));
                continue;
            }
            isConstant = false;
            Expr* value = settle(checkValue(piece.value, nullptr));
            Expr* part = value->type->isError() || !allowsOptions(value, piece) ? nullptr
                                                                               : formatPart(value, optionsExpr(piece));
            isGood &= part != nullptr;
            parts.push_back(part);
        }
        if (!isGood) {
            return errorExpr(range);
        }
        if (isConstant) {
            return globalValue(*makeGlobal("text", structExpr(coreType("Format"), {listExpr(partType, parts)})), range);
        }
        Expr* array = make(ExprKind::Array, types.array(partType, parts.size()), range);
        array->items = program.arena.copy(parts);
        Expr* format = structExpr(coreType("Format"), {make(ExprKind::ArraySlice, types.slice(partType, false), range,
                                                            temporary(array))});
        format->range = range;
        return format;
    }

    /// Keeps a value in memory while the statement around it runs.
    Expr* temporary(Expr* value, std::string_view name = "a value of this text") {
        Local* local = program.arena.create<Local>();
        local->name = name;
        local->type = value->type;
        local->range = value->range;
        Expr* expr = make(ExprKind::Temporary, value->type, value->range, value);
        expr->local = local;
        return expr;
    }

    Expr* variantExpr(const Type* type, std::string_view name, const std::vector<Expr*>& items, SourceRange range) {
        const List<Variant> variants = type->enumeration->variants;
        Expr* expr = make(ExprKind::Variant, type, range);
        expr->index = static_cast<uint64_t>(std::ranges::find(variants, name, &Variant::name) - variants.begin());
        expr->items = program.arena.copy(items);
        return expr;
    }
    Expr* partExpr(std::string_view name, const std::vector<Expr*>& items, SourceRange range) {
        const Type* type = coreType("FormatPart");
        resolveEnum(*type->enumeration);
        return variantExpr(type, name, items, range);
    }

    Expr* optionsExpr(const TextPiece& piece) {
        const auto choice = [&](std::string_view type, uint64_t index) {
            resolveEnum(*coreType(type)->enumeration);
            Expr* expr = make(ExprKind::Variant, coreType(type), piece.range);
            expr->index = index;
            return expr;
        };
        return structExpr(coreType("FormatOptions"),
                          {choice("Alignment", piece.alignment), choice("Notation", piece.notation),
                           numberExpr(piece.width, types.find("uint32")),
                           typedInteger(APSInt(APInt(64, static_cast<uint64_t>(int64_t{piece.precision}), true), false), types.int32, {})});
    }

    /// Reports options that mean nothing for a value.
    bool allowsOptions(const Expr* value, const TextPiece& piece) {
        // Generic code is written for all types.
        const bool isGeneric = body.function != nullptr &&
                               (!body.function->arguments.empty() ||
                                (body.function->owner != nullptr && !body.function->owner->arguments.empty()));
        const Type* type = value->type;
        while (type->is(TypeKind::Optional)) {
            type = type->element;
        }
        if (isGeneric || !isWritable(type)) {
            return true;
        }
        const char* problem = nullptr;
        if (type == coreType("Format")) {
            problem = piece.alignment != 0 || piece.width != 0 || piece.precision >= 0 || piece.notation != 0
                          ? "a text with values takes no options"
                          : nullptr;
        } else if (piece.precision >= 0 && !type->is(TypeKind::Float)) {
            problem = "only a number with a fraction has a precision";
        } else if (piece.notation == 3 && !type->is(TypeKind::Float)) {
            problem = "'e' is only for numbers with a fraction";
        } else if ((piece.notation == 1 || piece.notation == 2) && !type->is(TypeKind::Integer)) {
            problem = "'x' and 'b' are only for whole numbers";
        }
        if (problem != nullptr) {
            errorWithHint(piece.range, problem, std::format("this value has the type '{}'", toString(value->type)));
        }
        return problem == nullptr;
    }

    /// Whether the compiler knows how to write values of this type as text.
    bool isWritable(const Type* type) {
        switch (type->kind) {
        case TypeKind::Bool:
        case TypeKind::Integer:
        case TypeKind::Character: return true;
        case TypeKind::Float: return type->bits <= 64;
        case TypeKind::Slice: return type->element == types.char8;
        case TypeKind::Optional: return isWritable(type->element) || declaresFormattable(type->element);
        case TypeKind::Struct: return type == coreType("Format");
        case TypeKind::Enum:
            resolveEnum(*type->enumeration);
            return !type->enumeration->hasPayload && !declaresFormattable(type);
        default: return false;
        }
    }
    bool declaresFormattable(const Type* type) { return declares(type, *coreType("Formattable")->info); }

    /// The part of a text that writes a value, or null after an error.
    Expr* formatPart(Expr* value, Expr* options) {
        const Type* type = value->type;
        const SourceRange range = value->range;
        const Type* pointer = types.interfacePointer(coreType("Formattable"), false);
        if (type->is(TypeKind::InterfacePointer) && type->element == pointer->element) {
            return partExpr("Value", {coerce(value, pointer), options}, range);
        }
        if (declaresFormattable(type)) {
            Expr* place = hasAddress(value) && isAlignedPlace(value) ? value : temporary(value);
            Expr* address = make(ExprKind::Address, types.pointer(type, false), range, place);
            return partExpr("Value", {coerce(address, pointer), options}, range);
        }
        if (!isWritable(type)) {
            std::string hint = std::format("declare 'Formattable' on '{}', and give it a method 'format'", toString(type));
            if (type->is(TypeKind::Pointer)) {
                hint = "write '*' before it for the value it points to";
            } else if (type->is(TypeKind::Parameter)) {
                hint = std::format("write '{} : Formattable' where it is declared", toString(type));
            } else if (type->is(TypeKind::Result)) {
                hint = "it can be an error; write 'try' before it or 'catch' after it";
            } else if (type->is(TypeKind::Void) || type->is(TypeKind::Never)) {
                hint = "it gives no value";
            } else if (infoOf(type) == nullptr) {
                hint = "";
            }
            errorWithHint(range, std::format("{} cannot be written as text", quoted(type)), hint);
            return nullptr;
        }
        switch (type->kind) {
        case TypeKind::Bool: {
            Expr* word = make(ExprKind::If, types.string, range, value, textExpr("true", types.string, range));
            word->c = textExpr("false", types.string, range);
            return partExpr("Word", {word, options}, range);
        }
        case TypeKind::Integer:
            return partExpr(type->isSigned ? "Signed" : "Unsigned",
                            {coerceNumber(value, types.find(type->isSigned ? "int128" : "uint128")), options}, range);
        case TypeKind::Float:
            return partExpr("Real",
                            {coerce(value, types.float64),
                             numberExpr(type->bits == 16 ? 11 : type->bits == 32 ? 24 : 53, types.int32), options},
                            range);
        case TypeKind::Character:
            return type == types.char8 ? partExpr("Byte", {value, options}, range)
                                       : partExpr("Character", {coerceNumber(value, types.find("uint32")), options}, range);
        case TypeKind::Slice: return partExpr("Word", {coerce(value, types.string), options}, range);
        case TypeKind::Struct: return partExpr("Nested", {value}, range);
        case TypeKind::Enum: {
            Function* name = instantiate(*symbolsOf[&set.core].at("enumValueName").function, {{.name = "E", .type = type}});
            Expr* callee = functionValue(*name, range, true);
            Expr* call = make(ExprKind::Call, types.string, range, callee);
            call->items = program.arena.copy(std::vector<Expr*>{value});
            return partExpr("Word", {call, options}, range);
        }
        default: break; // An optional.
        }
        Expr* kept = value;
        Expr* again = value;
        if (value->kind != ExprKind::Local) {
            kept = temporary(value);
            again = make(ExprKind::Local, type, range);
            again->local = kept->local;
        }
        Expr* part = formatPart(convert(again, Conversion::Unwrap, type->element), options);
        if (part == nullptr) {
            return nullptr;
        }
        Expr* isNull = binaryOperation(BinaryOperator::Equal, kept, make(ExprKind::Null, type, range), range);
        Expr* choice = make(ExprKind::If, part->type, range, isNull,
                            partExpr("Word", {textExpr("null", types.string, range), options}, range));
        choice->c = part;
        return choice;
    }

    /// Changes a number or character to an integer type that has all its values.
    Expr* coerceNumber(Expr* value, const Type* type) {
        return value->type == type                 ? value
               : value->kind == ExprKind::Integer ? typedInteger(widened(*value->integer), type, value->range)
                                                  : convert(value, value->type->is(TypeKind::Integer) ? Conversion::Widen
                                                                                                      : Conversion::Cast,
                                                            type);
    }

    /// `value.format(writer, options)` on a type that the compiler can write.
    Expr* checkFormatCall(const CallExpr& node, Expr* base, const Type* type) {
        const SourceRange range = rangeOf(&node);
        if (node.arguments.size() != 2) {
            error(range, "'format' takes two arguments, a '*var TextWriter' and the 'FormatOptions'");
            return errorExpr(range);
        }
        const Type* writerType = types.interfacePointer(coreType("TextWriter"), true);
        Expr* writer = coerce(checkValue(node.arguments[0], writerType), writerType);
        Expr* options = coerce(checkValue(node.arguments[1], coreType("FormatOptions")), coreType("FormatOptions"));
        if (writer->kind == ExprKind::Error || options->kind == ExprKind::Error) {
            return errorExpr(range);
        }
        if (base->type->is(TypeKind::Pointer)) {
            base = make(ExprKind::Dereference, type, base->range, base);
        }
        Expr* part = formatPart(base, options);
        const Type* partType = coreType("FormatPart");
        Function* write = infoOf(partType)->methods.at("writeTo");
        Expr* call = make(ExprKind::Call, types.voidType, range, functionValue(*write, range, true));
        call->items = program.arena.copy(std::vector<Expr*>{
            make(ExprKind::Address, types.pointer(partType, false), range, temporary(part)), writer});
        return call;
    }

    /// Reports the use of a variable by code that runs while compiling.
    /// Finds out whether code can use a local. An inline function captures it
    /// if it belongs to the function around it.
    bool isUsable(Local* local, SourceRange range) {
        const auto end = body.locals.begin() + static_cast<ptrdiff_t>(body.outerLocals);
        if (std::find(body.locals.begin(), end, local) == end) {
            return true;
        }
        if (const auto context = inlineContexts.find(body.function); context != inlineContexts.end()) {
            auto& captures = context->second.captures;
            if (!std::ranges::contains(captures, local, &std::pair<Local*, SourceRange>::first)) {
                captures.emplace_back(local, range);
            }
            return true;
        }
        errorWithHint(range, std::format("'{}' is known only when the program runs", local->name),
                      "a constant can use what is declared with 'comptime val'");
        return false;
    }

    Expr* checkName(const NameExpr& node) {
        const SourceRange range = rangeOf(&node);
        const std::string_view name = node.name.text;
        if (name.empty()) {
            ++errorsFound;
            return errorExpr(range);
        }
        if (name == "_") {
            error(range, "'_' has no value");
            return errorExpr(range);
        }
        if (Local* local = findLocal(name)) {
            noteLocal(range, *local);
            if (local->constant != nullptr) {
                return globalValue(*local->constant, range);
            }
            if (!isUsable(local, range)) {
                return errorExpr(range);
            }
            Expr* value = make(ExprKind::Local, local->type, range);
            value->local = local;
            if (std::ranges::contains(body.present, local)) {
                return convert(value, Conversion::Unwrap, local->type->element);
            }
            return value;
        }
        if (isBuiltinFunction(name)) {
            error(range, "'{}' is built in and can only be called", name);
            return errorExpr(range);
        }
        if (const GenericArgument* argument = findArgument(name)) {
            noteArgument(node.name, *argument);
            if (argument->value == nullptr) {
                error(range, "'{}' is a type, and a value is needed here", name);
                return errorExpr(range);
            }
            Expr* copy = program.arena.create<Expr>(*argument->value);
            copy->range = range;
            return copy;
        }
        const auto found = symbols().find(name);
        if (found == symbols().end()) {
            if (Symbol* common = coreSymbol(name)) {
                noteSymbol(node.name, *common, coreModuleOf(name));
                return symbolValue(*common, node.name, &node, node.arguments);
            }
            types.find(name) != nullptr ? error(range, "'{}' is a type, and a value is needed here", name)
                                        : error(range, "there is no '{}' here", name);
            return errorExpr(range);
        }
        noteSymbol(node.name, found->second, module);
        return symbolValue(found->second, node.name, &node, node.arguments);
    }

    Expr* symbolValue(Symbol& symbol, const Name& name, const Node* node, List<Node*> arguments) {
        const SourceRange range = rangeOf(node);
        if (symbol.function != nullptr) {
            Function* function = withArguments(*symbol.function, arguments, range);
            return function != nullptr ? functionValue(*function, range, calledNode == node) : errorExpr(range);
        }
        if (!arguments.empty() && symbol.generic == nullptr) {
            error(range, "'{}' takes no type arguments", name.text);
            return errorExpr(range);
        }
        if (symbol.global != nullptr) {
            return globalValue(*symbol.global, range);
        }
        if (symbol.value != nullptr) {
            Expr* copy = program.arena.create<Expr>(*symbol.value);
            copy->range = range;
            return copy;
        }
        if (!symbol.problem.empty()) {
            error(rangeOf(name), "'{}' cannot be used: {}", name.text, symbol.problem);
            return errorExpr(range);
        }
        symbol.isUsed = true;
        if (symbol.type != nullptr && symbol.type->isError()) {
            return errorExpr(range);
        }
        error(range, "'{}' is a {}, and a value is needed here", name.text,
              symbol.import != nullptr ? "module" : "type");
        return errorExpr(range);
    }

    bool foundUse = false; ///< Whether there may be functions that have to be checked now.
    void markUsed(Function& function, SourceRange range) {
        if (!function.isUsed) {
            function.isUsed = foundUse = true;
            usePlaces[&function] = {module, range, body.function};
        }
    }

    Expr* functionValue(Function& function, SourceRange range, bool isCalled) {
        markUsed(function, range);
        resolveSignature(function);
        if (function.type == nullptr && function.signature == State::Done) {
            // Its errors are known only after its body.
            if (function.check == State::Busy || bodyDepth > 200) {
                errorWithHint(range, std::format("the errors of '{}' depend on this call", function.name),
                              "name its error type, as in 'ParseError!int32'");
                return errorExpr(range);
            }
            checkBody(function);
        }
        if (function.type == nullptr) {
            error(range, "the parameters of '{}' depend on '{}' itself", function.name, function.name);
            return errorExpr(range);
        }
        if (function.type->isError()) {
            return errorExpr(range);
        }
        if (!isCalled && function.isVariadic) {
            error(range, "a function with '...' can only be called");
            return errorExpr(range);
        }
        if (!isCalled && function.isUnsafe && !body.inUnsafe) {
            errorWithHint(range, std::format("'{}' is unsafe, and its type does not show that", function.name),
                          "write 'unsafe' before it");
        }
        if (function.success->is(TypeKind::Type) && (!isCalled || !body.buildsType)) {
            errorWithHint(range, std::format("'{}' builds a type, and a type is no value here", function.name),
                          std::format("write 'type Name = comptime {}(...);' outside of all functions", function.name));
            return errorExpr(range);
        }
        Expr* value = make(ExprKind::Function, function.type, range);
        value->function = &function;
        return value;
    }

    Expr* globalValue(Global& global, SourceRange range) {
        resolveGlobal(global);
        if (global.state != State::Done) {
            error(range, "the value of '{}' depends on itself", global.name);
            return errorExpr(range);
        }
        if (global.type->isError() || (global.value != nullptr && global.value->kind == ExprKind::Error)) {
            return errorExpr(range);
        }
        if (global.isExtern) {
            Expr* expr = make(ExprKind::Global, global.type, range);
            expr->global = &global;
            return expr;
        }
        // An immutable number is as good as a literal, for example as a length.
        const Expr* value = global.value;
        if (!global.isMutable && (value->kind == ExprKind::Integer || value->kind == ExprKind::Float)) {
            Expr* copy = program.arena.create<Expr>(*value);
            copy->range = range;
            return copy;
        }
        if (value->kind == ExprKind::Unknown) {
            Expr* copy = program.arena.create<Expr>(*value);
            copy->range = range;
            return copy;
        }
        Expr* expr = make(ExprKind::Global, global.type, range);
        expr->global = &global;
        return expr;
    }

    /// Follows a pointer to a struct, array or slice, so that x.y works on it.
    Expr* followPointer(Expr* value) {
        if (value->type->is(TypeKind::Pointer)) {
            const Type* target = value->type->element;
            if (target->is(TypeKind::Struct) || target->is(TypeKind::Enum) || target->isRow() || target->is(TypeKind::Slice)) {
                return make(ExprKind::Dereference, target, value->range, value);
            }
        }
        return value;
    }

    Expr* checkMember(const MemberExpr& node) {
        const SourceRange range = rangeOf(&node);
        const std::string_view name = node.name.text;
        if (name.empty()) {
            ++errorsFound;
            checkValue(node.base, nullptr);
            return errorExpr(range);
        }
        if (isSuggested(node.name)) {
            suggestMembers(node);
        }
        if (const Outside outside = asOutside(&node); outside.isOutside) {
            return outside.symbol != nullptr ? symbolValue(*outside.symbol, node.name, &node, node.arguments)
                                             : errorExpr(range);
        }
        if (const Type* type = asTypeName(node.base)) {
            if (type->isError()) {
                return errorExpr(range);
            }
            if (TypeInfo* info = infoOf(type)) {
                const auto found = info->methods.find(name);
                if (found != info->methods.end()) {
                    noteMethod(node.name, *found->second);
                    checkAccess(found->second->isPublic, *info, node.name);
                    Function* function = withArguments(*found->second, node.arguments, range);
                    return function != nullptr ? functionValue(*function, range, calledNode == &node)
                                               : errorExpr(range);
                }
                if (type->is(TypeKind::Enum)) {
                    return checkVariant(node.name, type, nullptr, range);
                }
            }
            error(rangeOf(node.name), "{} has no function '{}'", quoted(type), name);
            return errorExpr(range);
        }
        Expr* base = followPointer(settle(checkValue(node.base, nullptr)));
        const Type* type = base->type;
        if (type->isError()) {
            return errorExpr(range);
        }
        if (type->isRow() && name == "length") {
            return lengthOf(type, range);
        }
        if (type->is(TypeKind::Vector)) {
            const size_t index = name.size() == 1 ? std::string_view("xyzw").find(name) : std::string_view::npos;
            if (index < 4 && index < type->length) {
                return make(ExprKind::Element, type->element, range, base,
                            typedInteger(APSInt(APInt(64, index), true), types.usize, range));
            }
        }
        if (type->is(TypeKind::Slice) && name == "length") {
            return make(ExprKind::Length, types.usize, range, base);
        }
        if (type->is(TypeKind::Slice) && name == "pointer") {
            return make(ExprKind::Data, types.pointer(type->element, type->isMutable), range, base);
        }
        if (type->is(TypeKind::Struct)) {
            resolveStruct(*type->structure);
            const List<Field> fields = type->structure->fields;
            for (size_t i = 0; i < fields.size(); ++i) {
                if (fields[i].name == name) {
                    noteField(node.name, fields[i], *type->structure);
                    if (fields[i].type->isError()) {
                        return errorExpr(range);
                    }
                    checkAccess(fields[i].isPublic, *type->structure, node.name);
                    if (fields[i].isShared && !body.inUnsafe && assignedNode != &node) {
                        errorWithHint(range, std::format("reading '{}' is unsafe, because it is in a union", name),
                                      "it is right only if this field was written last; write 'unsafe' before it");
                    }
                    Expr* field = make(ExprKind::Field, fields[i].type, range, base);
                    field->index = i;
                    return field;
                }
            }
        }
        if (type->is(TypeKind::Struct) && type->structure->hidden.contains(name)) {
            error(rangeOf(node.name), "the field '{}' cannot be used: {}", name, type->structure->hidden.at(name));
            return errorExpr(range);
        }
        if (const TypeInfo* info = infoOf(type); info != nullptr && info->methods.contains(name)) {
            noteMethod(node.name, *info->methods.at(name));
            error(rangeOf(node.name), "'{}' is a method and must be called", name);
            return errorExpr(range);
        }
        std::string hint;
        if (isOpaque(type)) {
            hint = "C hides what is in it";
        }
        if (type->is(TypeKind::Result)) {
            hint = "it can be an error; write 'try' before it or 'catch' after it";
        }
        if (type->is(TypeKind::Optional)) {
            hint = "it can be null; check it first, or use '\?\?'";
        }
        errorWithHint(rangeOf(node.name), std::format("{} has no '{}'", withArticle(type), name), hint);
        return errorExpr(range);
    }

    /// The type that a name stands for, or null if it stands for a value.
    const Type* asTypeName(const Node* node) {
        if (const Outside outside = asOutside(node); outside.symbol != nullptr) {
            const Symbol& symbol = *outside.symbol;
            const bool isType = symbol.type != nullptr || symbol.alias != nullptr || symbol.generic != nullptr;
            const auto* member = as<MemberExpr>(node);
            return isType ? typeOf(*outside.symbol, member->name, outside.module, member->arguments) : nullptr;
        }
        const auto* name = as<NameExpr>(node);
        if (name == nullptr || findLocal(name->name.text) != nullptr) {
            return nullptr;
        }
        if (const GenericArgument* argument = findArgument(name->name.text)) {
            noteArgument(name->name, *argument);
            return argument->type;
        }
        if (name->name.text == "Self" && currentType != nullptr) {
            noteBuiltin(name->name, NameKind::Type, currentType->type);
            return currentType->type;
        }
        if (const Type* builtin = types.find(name->name.text)) {
            noteBuiltin(name->name, NameKind::Type, builtin);
            return builtin;
        }
        const auto found = symbols().find(name->name.text);
        if (found == symbols().end() || (found->second.type == nullptr && found->second.alias == nullptr &&
                                         found->second.generic == nullptr)) {
            return nullptr;
        }
        NamedType* named = program.arena.create<NamedType>();
        named->firstToken = node->firstToken;
        named->endToken = node->endToken;
        named->path = program.arena.copy(std::vector<Name>{name->name});
        named->arguments = name->arguments;
        return resolveNamed(*named);
    }

    Expr* checkIndex(const IndexExpr& node) {
        const SourceRange range = rangeOf(&node);
        Expr* base = followPointer(settle(checkValue(node.base, nullptr)));
        Expr* index = checkIndexValue(node.index);
        const Type* type = base->type;
        if (type->isError() || index->kind == ExprKind::Error) {
            return errorExpr(range);
        }
        if (type->isRow()) {
            if (index->kind == ExprKind::Integer &&
                (index->integer->isNegative() || index->integer->getActiveBits() > 64 ||
                 index->integer->getZExtValue() >= type->length)) {
                error(index->range, "this index is outside the {}, which has {} elements",
                      type->is(TypeKind::Array) ? "array" : "vector", type->length);
                return errorExpr(range);
            }
            return make(ExprKind::Element, type->element, range, base, index);
        }
        if (type->is(TypeKind::Slice)) {
            return make(ExprKind::SliceElement, type->element, range, base, index);
        }
        error(base->range, "{} has no elements", withArticle(type));
        return errorExpr(range);
    }

    Expr* checkIndexValue(const Node* node) {
        Expr* index = checkValue(node, types.usize);
        if (index->isUntyped && index->kind == ExprKind::Integer && !index->type->is(TypeKind::Character)) {
            return coerce(index, types.usize);
        }
        index = settle(index);
        if (!isIntegral(index->type) && !index->type->isError()) {
            error(index->range, "an index is an integer, not {}", quoted(index->type));
            return errorExpr(index->range);
        }
        return index;
    }

    Expr* checkSlice(const SliceExpr& node, bool isMutable) {
        const SourceRange range = rangeOf(&node);
        Expr* base = followPointer(settle(checkValue(node.base, nullptr)));
        Expr* low = node.low != nullptr ? checkIndexValue(node.low) : nullptr;
        Expr* high = node.high != nullptr ? checkIndexValue(node.high) : nullptr;
        const Type* type = base->type;
        if (type->isError() || (low != nullptr && low->kind == ExprKind::Error) ||
            (high != nullptr && high->kind == ExprKind::Error)) {
            return errorExpr(range);
        }
        if (type->isRow()) {
            if (!isPlace(base)) {
                errorWithHint(base->range, type->is(TypeKind::Array) ? "this array is a temporary value and has no address"
                                                                        : "this vector is a temporary value and has no address",
                              "store it in a variable first");
                return errorExpr(range);
            }
            if ((isMutable && !requireMutable(base, "change")) || !requireAligned(base)) {
                return errorExpr(range);
            }
            for (const Expr* bound : {low, high}) {
                if (bound != nullptr && bound->kind == ExprKind::Integer &&
                    (bound->integer->isNegative() || bound->integer->getActiveBits() > 64 ||
                     bound->integer->getZExtValue() > type->length)) {
                    error(bound->range, "this is outside the {}, which has {} elements", type->is(TypeKind::Array) ? "array" : "vector",
                          type->length);
                    return errorExpr(range);
                }
            }
            base = make(ExprKind::ArraySlice, types.slice(type->element, isMutable), base->range, base);
        } else if (type->is(TypeKind::Slice)) {
            if (isMutable && !type->isMutable) {
                errorWithHint(base->range, "this slice is read-only",
                              std::format("it would need the type '{}'",
                                          toString(types.slice(type->element, true))));
                return errorExpr(range);
            }
        } else {
            error(base->range, "{} has no elements", withArticle(type));
            return errorExpr(range);
        }
        Expr* slice = make(ExprKind::SliceOf, types.slice(type->element, isMutable), range, base, low);
        slice->c = high;
        return slice;
    }

    // ------------------------------------------------------------ calls

    static bool isBuiltinFunction(std::string_view name) {
        constexpr std::string_view names[] = {
            "cast", "truncate", "bitCast", "sizeOf", "alignOf", "typeInfo", "typeName", "embed",
            "compileError", "uninitialized", "offset", "sliceFrom", "volatileRead", "volatileWrite",
            "expect",
        };
        return std::ranges::contains(names, name);
    }

    Expr* checkCall(const CallExpr& node, const Type* wanted) {
        const SourceRange range = rangeOf(&node);
        if (const auto* name = as<NameExpr>(node.callee); name != nullptr && isSuggested(name->name)) {
            suggestNames(Suggestions::Place::Value, wanted);
        }
        if (const auto* member = as<MemberExpr>(node.callee); member != nullptr && isSuggested(member->name)) {
            suggestMembers(*member);
        }
        if (const auto* variant = as<VariantExpr>(node.callee)) {
            return checkVariant(variant->name, wanted, &node, range);
        }
        if (const auto* member = as<MemberExpr>(node.callee)) {
            const Type* type = asTypeName(member->base);
            if (type != nullptr && type->is(TypeKind::Enum) && !infoOf(type)->methods.contains(member->name.text)) {
                return checkVariant(member->name, type, &node, range);
            }
        }
        if (const auto* name = as<NameExpr>(node.callee);
            name != nullptr && isBuiltinFunction(name->name.text) && findLocal(name->name.text) == nullptr) {
            noteBuiltin(name->name, NameKind::Builtin, nullptr);
            return checkBuiltinCall(node, *name);
        }
        if (const auto* member = as<MemberExpr>(node.callee); member != nullptr && member->name.text == "pointerIn") {
            if (const auto* name = as<NameExpr>(member->base)) {
                if (const Local* field = findFieldInfo(name->name.text)) {
                    return checkFieldOf(node, field);
                }
            }
        }
        Expr* self = nullptr;
        Expr* callee = nullptr;
        std::vector<Expr*> ready;
        if (const auto* member = as<MemberExpr>(node.callee);
            member != nullptr && !asModule(member->base).isModule && asTypeName(member->base) == nullptr) {
            Expr* base = settle(checkValue(member->base, nullptr));
            const Type* owner = base->type->is(TypeKind::Pointer) ? base->type->element : base->type;
            if (TypeInfo* info = infoOf(owner)) {
                const auto found = info->methods.find(member->name.text);
                if (found != info->methods.end()) {
                    Function* method = found->second;
                    noteMethod(member->name, *method);
                    checkAccess(method->isPublic, *info, member->name);
                    if (owner->is(TypeKind::InterfacePointer)) {
                        return checkMethodCall(node, *member, base, *method);
                    }
                    self = selfArgument(*method, base, member->name);
                    if (self == nullptr) {
                        return errorExpr(range);
                    }
                    if (method->isTemplate) {
                        method = inferArguments(*method, node, member->arguments, self, wanted, ready);
                    } else if (!member->arguments.empty()) {
                        method = withArguments(*method, member->arguments, rangeOf(member));
                    }
                    if (method == nullptr) {
                        return errorExpr(range);
                    }
                    resolveSignature(*method);
                    callee = functionValue(*method, rangeOf(member->name), true);
                }
            } else if (member->name.text == "isLessThan" && isOrdered(owner)) {
                return checkLessThan(node, base, owner);
            } else if (member->name.text == "format" && isWritable(owner)) {
                return checkFormatCall(node, base, owner);
            }
        } else if (Function* generic = templateOf(node.callee)) {
            List<Node*> given;
            if (const auto* name = as<NameExpr>(node.callee)) {
                given = name->arguments;
            } else {
                given = as<MemberExpr>(node.callee)->arguments;
            }
            Function* function = inferArguments(*generic, node, given, nullptr, wanted, ready);
            if (function == nullptr) {
                return errorExpr(range);
            }
            callee = functionValue(*function, rangeOf(node.callee), true);
        }
        if (callee == nullptr) {
            const Node* const outer = std::exchange(calledNode, node.callee);
            callee = settle(checkValue(node.callee, nullptr));
            calledNode = outer;
        }
        if (callee->type->isError()) {
            for (const Node* argument : node.arguments) {
                checkValue(argument, nullptr);
            }
            return errorExpr(range);
        }
        if (!callee->type->isCallable()) {
            error(callee->range, "{} cannot be called", withArticle(callee->type));
            return errorExpr(range);
        }
        Function* function = callee->kind == ExprKind::Function ? callee->function : nullptr;
        if (function != nullptr && function->isUnsafe && !body.inUnsafe) {
            errorWithHint(range, std::format("calling '{}' is unsafe", function->name),
                          function->isExtern
                              ? "the compiler cannot check what C does with a pointer; write 'unsafe' before the call"
                              : "write 'unsafe' before the call");
        }
        std::vector<Expr*> arguments;
        if (!checkArguments(node, callee->type, function, self, arguments, ready)) {
            return errorExpr(range);
        }
        Expr* call = make(ExprKind::Call, callee->type->element, range, callee);
        call->items = program.arena.copy(arguments);
        return call;
    }

    /// The first argument of a method call, or null after an error.
    Expr* selfArgument(const Function& method, Expr* base, const Name& name) {
        const auto parameters = method.declaration->parameters;
        if (parameters.empty() || parameters[0].kind == Parameter::Kind::Normal ||
            parameters[0].kind == Parameter::Kind::Variadic) {
            errorWithHint(rangeOf(name), std::format("'{}' has no 'self'", method.name),
                          std::format("call it as '{}.{}(...)'", method.owner->name, method.name));
            return nullptr;
        }
        const bool isPointer = base->type->is(TypeKind::Pointer);
        if (parameters[0].kind == Parameter::Kind::Self) {
            return isPointer ? make(ExprKind::Dereference, method.owner->type, base->range, base) : base;
        }
        const bool wantsMutable = parameters[0].kind == Parameter::Kind::SelfMutablePointer;
        const Type* type = types.pointer(method.owner->type, wantsMutable);
        if (isPointer) {
            if (wantsMutable && !base->type->isMutable) {
                error(base->range, "'{}' changes the value, and this pointer is read-only", method.name);
                return nullptr;
            }
            return coerce(base, type);
        }
        if (wantsMutable && !requireMutable(base, std::format("call '{}' on", method.name))) {
            return nullptr;
        }
        return make(ExprKind::Address, type, base->range, base);
    }

    bool checkArguments(const CallExpr& node, const Type* type, const Function* function, Expr* self,
                        std::vector<Expr*>& arguments, const std::vector<Expr*>& ready = {}) {
        bool good = true;
        if (self != nullptr) {
            arguments.push_back(self);
        }
        const size_t wanted = type->parameters.size();
        for (size_t i = 0; i < node.arguments.size(); ++i) {
            const Node* argument = node.arguments[i];
            const size_t index = arguments.size();
            const Type* const parameter = index < wanted ? type->parameters[index] : nullptr;
            // The type of the elements was not known yet when these were checked.
            const bool isList = argument->kind == NodeKind::ArrayLiteral || argument->kind == NodeKind::ArrayFill;
            const bool isReady = i < ready.size() && ready[i] != nullptr && !(isList && ready[i]->type != parameter);
            Expr* value = isReady ? ready[i] : checkValue(argument, parameter);
            if (index < wanted) {
                value = coerce(value, type->parameters[index]);
            } else if (function != nullptr && function->isVariadic) {
                value = variadicArgument(value);
            } else if (index == wanted) {
                const size_t hidden = self != nullptr ? 1 : 0;
                error(rangeOf(argument), "too many arguments: this takes {}, and {} are given",
                      wanted - hidden, node.arguments.size());
                good = false;
            }
            good &= value->kind != ExprKind::Error;
            arguments.push_back(value);
        }
        for (size_t i = arguments.size(); i < wanted; ++i) {
            Expr* defaultValue = function != nullptr ? function->defaults[i] : nullptr;
            if (defaultValue == nullptr) {
                const std::string which = function != nullptr && !function->parameters[i]->name.empty()
                                              ? std::format("'{}'", function->parameters[i]->name)
                                              : std::format("number {}", i + 1);
                error(rangeOf(&node), "the argument {} is missing", which);
                return false;
            }
            good &= defaultValue->kind != ExprKind::Error;
            arguments.push_back(defaultValue);
        }
        return good;
    }

    /// Converts as C does for the arguments behind `...`.
    Expr* variadicArgument(Expr* value) {
        if (value->kind == ExprKind::String) {
            return coerce(value, types.pointer(types.char8, false));
        }
        value = settle(value);
        const Type* type = value->type;
        if (type->isError()) {
            return value;
        }
        if (type->is(TypeKind::Float) && type->bits < 64) {
            return coerce(value, types.float64);
        }
        if (type->is(TypeKind::Integer) && type->bits < 32) {
            return coerce(value, types.int32);
        }
        if ((type->is(TypeKind::Character) || type->is(TypeKind::Bool)) && type->bits < 32) {
            return convert(value, Conversion::Cast, types.int32);
        }
        if (type->isNullable() || type->is(TypeKind::Pointer) || type->is(TypeKind::Character) ||
            (!type->is(TypeKind::Array) && existsInC(type))) {
            return value;
        }
        errorWithHint(value->range, std::format("{} cannot be passed to C here", withArticle(type)),
                      type->is(TypeKind::Slice) ? "pass its '.pointer' and '.length'" : "");
        return errorExpr(value->range);
    }

    Expr* checkBuiltinCall(const CallExpr& node, const NameExpr& callee) {
        const SourceRange range = rangeOf(&node);
        const std::string_view name = callee.name.text;
        const bool isSize = name == "sizeOf" || name == "alignOf";
        const bool isCast = name == "cast" || name == "truncate";
        if (name == "offset" || name == "sliceFrom") {
            return checkPointerCall(node, name);
        }
        if (name == "expect") {
            return checkExpect(node);
        }
        if (name == "volatileRead" || name == "volatileWrite") {
            return checkVolatile(node, name);
        }
        if (name == "uninitialized") {
            if (callee.arguments.size() != 1 || !node.arguments.empty()) {
                error(range, "write the type, as in 'uninitialized<[1024]uint8>()'");
                return errorExpr(range);
            }
            requireUnsafe(range, name);
            const Type* type = resolveValueType(callee.arguments[0], "this gives");
            return type->isError() ? errorExpr(range) : make(ExprKind::Uninitialized, type, range);
        }
        if (name == "typeName" || name == "typeInfo" || name == "embed" || name == "compileError") {
            return checkComptimeCall(node, callee, name);
        }
        if (!isSize && !isCast && name != "bitCast") {
            error(rangeOf(&callee), "'{}' cannot be used here", name);
            return errorExpr(range);
        }
        if (callee.arguments.size() != 1) {
            error(rangeOf(&callee), "write the type, as in '{}<int32>{}'", name, isSize ? "()" : "(x)");
            return errorExpr(range);
        }
        if (node.arguments.size() != (isSize ? 0u : 1u)) {
            error(range, "'{}' takes {}", name, isSize ? "no arguments" : "one argument");
            return errorExpr(range);
        }
        const Type* type = resolveValueType(callee.arguments[0], isSize ? "a size belongs to" : "a cast gives");
        if (isSize) {
            if (type->isError()) {
                return errorExpr(range);
            }
            if (isAbstract(type)) {
                return make(ExprKind::Unknown, types.usize, range);
            }
            sawUnfinished = false;
            const Layout layout = layoutOf(type);
            if (sawUnfinished) {
                error(range, "the size of {} depends on itself", quoted(type));
                return errorExpr(range);
            }
            const uint64_t result = name == "sizeOf" ? layout.size : layout.alignment;
            return typedInteger(APSInt(APInt(64, result), true), types.usize, range);
        }
        // A call has a type of its own, and generic code must not guess this one.
        const bool isCall = as<CallExpr>(node.arguments[0]) != nullptr;
        Expr* value = checkValue(node.arguments[0], isCall ? nullptr : type);
        if (name == "cast" && value->isUntyped) {
            // A literal already has the right type, unless a character becomes
            // a number or the other way round.
            if (Expr* direct = tryCoerce(value, type)) {
                return direct;
            }
        }
        value = settle(value);
        const Type* from = value->type;
        if (type->isError() || from->isError()) {
            return errorExpr(range);
        }
        if (name == "bitCast") {
            requireUnsafe(range, name);
            if (isAbstract(from) || isAbstract(type)) {
                return make(ExprKind::Unknown, type, range);
            }
            if (from->is(TypeKind::Void) || from->is(TypeKind::Never)) {
                error(range, "{} has no bytes", quoted(from));
                return errorExpr(range);
            }
            for (const Type* one : {from, type}) {
                if (!isCopyable(one)) {
                    error(range, "{} is a resource, and a second one with the same bytes would be released twice", quoted(one));
                    return errorExpr(range);
                }
            }
            // The elements of a vector can be followed by free space, which does not count.
            const auto sizeOf = [this](const Type* t) {
                return t->is(TypeKind::Vector) ? t->length * layoutOf(t->element).size : layoutOf(t).size;
            };
            if (sizeOf(from) != sizeOf(type) && layoutOf(from).size != layoutOf(type).size) {
                error(range, "{} and {} have different sizes: {} and {} bytes", quoted(from), quoted(type), sizeOf(from), sizeOf(type));
                return errorExpr(range);
            }
            return place(convert(value, Conversion::Reinterpret, type), range);
        }
        if (name == "truncate") {
            const bool isKnown = !isAbstract(from) && !isAbstract(type);
            const bool sameShape = from->is(TypeKind::Vector) == type->is(TypeKind::Vector) &&
                                   (!type->is(TypeKind::Vector) || from->length == type->length);
            if (!sameShape || !isIntegral(laneOf(from)) || !isIntegral(laneOf(type)) ||
                (isKnown && laneOf(type)->bits > laneOf(from)->bits)) {
                error(range, "'truncate' makes an integer shorter, and cannot turn {} into {}", quoted(from),
                      quoted(type));
                return errorExpr(range);
            }
            return place(convert(value, Conversion::Truncate, type), range);
        }
        if (!castable(from, type)) {
            error(range, "there is no conversion from {} to {}", quoted(from), quoted(type));
            return errorExpr(range);
        }
        if (value->kind == ExprKind::Variant) {
            // The number of a known value is known too.
            value = integerExpr(*from->enumeration->variants[value->index].value, from->enumeration->tag, range);
        }
        if (value->kind == ExprKind::Integer && type->is(TypeKind::Enum)) {
            const List<Variant> variants = type->enumeration->variants;
            for (size_t i = 0; i < variants.size(); ++i) {
                if (widened(*variants[i].value) == widened(*value->integer)) {
                    Expr* variant = make(ExprKind::Variant, type, range);
                    variant->index = i;
                    return variant;
                }
            }
            error(range, "no value of {} has this number", quoted(type));
            return errorExpr(range);
        }
        if (value->kind == ExprKind::Integer && !type->is(TypeKind::Float) && !isAbstract(type)) {
            const APSInt number = widened(*value->integer);
            if (!fits(number, type)) {
                error(range, "this value does not fit in {}", quoted(type));
                return errorExpr(range);
            }
            return typedInteger(number, type, range);
        }
        return place(convert(value, Conversion::Cast, type), range);
    }

    Expr* textExpr(std::string text, const Type* type, SourceRange range) {
        Expr* expr = make(ExprKind::String, type, range);
        expr->text = program.texts.emplace_back(std::move(text));
        return expr;
    }

    Expr* checkComptimeCall(const CallExpr& node, const NameExpr& callee, std::string_view name) {
        const SourceRange range = rangeOf(&node);
        const bool isTypeName = name == "typeName" || name == "typeInfo";
        if (callee.arguments.size() != (isTypeName ? 1u : 0u) || node.arguments.size() != (isTypeName ? 0u : 1u)) {
            errorWithHint(range, std::format("'{}' takes {}", name, isTypeName ? "a type" : "one text"),
                          std::format("write it as in '{}{}'", name, isTypeName ? "<int32>()" : "(\"text\")"));
            return errorExpr(range);
        }
        if (isTypeName) {
            const Type* type = resolveType(callee.arguments[0]);
            if (type->isError()) {
                return errorExpr(range);
            }
            if (name == "typeInfo") {
                return isAbstract(type) ? make(ExprKind::Unknown, coreType("TypeInfo"), range) : describeType(type, range);
            }
            return isAbstract(type) ? make(ExprKind::Unknown, types.string, range)
                                    : textExpr(toString(type), types.string, range);
        }
        const Expr* text = checkConstant(node.arguments[0], types.string, "this text");
        if (text->kind == ExprKind::Unknown) {
            return make(ExprKind::Unknown, name == "embed" ? types.slice(types.find("uint8"), false) : types.never, range);
        }
        if (text->kind != ExprKind::String) {
            return errorExpr(range);
        }
        if (name == "compileError") {
            const bool isGeneric = (currentType != nullptr && currentType->isAbstract) ||
                                   (body.function != nullptr && body.function->isAbstract);
            const UsePlace* const use = module->isLibrary ? outerUse() : nullptr;
            if (!isGeneric && use != nullptr) {
                // The mistake is in the code that uses the library.
                Module* const inner = std::exchange(module, use->module);
                ++errorsFound;
                module->diagnostics.error(use->range, std::string(text->text));
                module = inner;
            } else if (!isGeneric) {
                error(range, "{}", text->text);
            }
            body.isCutOff = true;
            return make(ExprKind::Unknown, types.never, range);
        }
        const llvm::StringRef wanted(text->text);
        if (wanted.empty() || wanted.starts_with("/") || wanted.contains('\\') || wanted.contains(':') ||
            llvm::is_contained(llvm::split(wanted, '/'), "..")) {
            errorWithHint(rangeOf(node.arguments[0]), "this is not the path of a file of the program",
                          "write it from the folder of the first file or of the package, with '/' between the names");
            return errorExpr(range);
        }
        // The files of a package are next to its code, whatever program uses it.
        const bool isInPackage = module->package != nullptr && !module->package->name.empty();
        llvm::SmallString<256> path(isInPackage ? module->package->folder.generic_string()
                                                : llvm::sys::path::parent_path(set.modules[0].file->path()).str());
        llvm::sys::path::append(path, wanted);
        const auto file = llvm::MemoryBuffer::getFile(path, false, false);
        if (!file) {
            error(rangeOf(node.arguments[0]), "'{}' cannot be read: {}", std::string_view(path), file.getError().message());
            return errorExpr(range);
        }
        return textExpr((*file)->getBuffer().str(), types.slice(types.find("uint8"), false), range);
    }

    void requireUnsafe(SourceRange range, std::string_view name) {
        if (!body.inUnsafe) {
            errorWithHint(range, std::format("'{}' is unsafe", name), "write 'unsafe' before the call");
        }
    }

    /// `offset(pointer, count)` and `sliceFrom(pointer, length)`
    Expr* checkPointerCall(const CallExpr& node, std::string_view name) {
        const SourceRange range = rangeOf(&node);
        const bool isOffset = name == "offset";
        if (node.arguments.size() != 2) {
            error(range, "'{}' takes a pointer and a {}", name, isOffset ? "distance" : "length");
            return errorExpr(range);
        }
        requireUnsafe(range, name);
        Expr* pointer = settle(checkValue(node.arguments[0], nullptr));
        const Type* wanted = isOffset ? types.isize : types.usize;
        Expr* count = checkValue(node.arguments[1], wanted);
        // The length of a slice is a natural distance too.
        if (!isOffset || count->type != types.usize) {
            count = coerce(count, wanted);
        }
        const Type* type = pointer->type;
        if (type->isError() || count->kind == ExprKind::Error) {
            return errorExpr(range);
        }
        if (!type->is(TypeKind::Pointer) || type->element->is(TypeKind::Void) || isOpaque(type->element)) {
            error(pointer->range, "'{}' needs a pointer to a value, not {}", name, quoted(type));
            return errorExpr(range);
        }
        return isOffset ? make(ExprKind::Offset, type, range, pointer, count)
                        : make(ExprKind::MakeSlice, types.slice(type->element, type->isMutable), range,
                               pointer, count);
    }

    Expr* checkVolatile(const CallExpr& node, std::string_view name) {
        const SourceRange range = rangeOf(&node);
        const bool isRead = name == "volatileRead";
        if (node.arguments.size() != (isRead ? 1u : 2u)) {
            error(range, "'{}' takes a pointer{}", name, isRead ? "" : " and a value");
            return errorExpr(range);
        }
        requireUnsafe(range, name);
        Expr* pointer = settle(checkValue(node.arguments[0], nullptr));
        const Type* type = pointer->type->is(TypeKind::Pointer) ? pointer->type->element : nullptr;
        Expr* value = isRead ? nullptr : checkValue(node.arguments[1], type);
        if (pointer->type->isError() || (value != nullptr && value->type->isError())) {
            return errorExpr(range);
        }
        if (type == nullptr || (!isRead && !pointer->type->isMutable)) {
            error(pointer->range, "'{}' needs {}, not {}", name, isRead ? "a pointer" : "a pointer that can be written through",
                  quoted(pointer->type));
            return errorExpr(range);
        }
        const bool isPlain = isNumeric(type) || type->is(TypeKind::Character) || type->is(TypeKind::Pointer) || type->isNullable();
        if (!isPlain || (!isAbstract(type) && type->bits > 64)) {
            errorWithHint(pointer->range, std::format("{} cannot be read or written in one step", quoted(type)),
                          "use a number of up to 64 bits, a character or a pointer");
            return errorExpr(range);
        }
        if (isRead) {
            return make(ExprKind::VolatileRead, type, range, pointer);
        }
        value = coerce(value, type);
        return value->kind == ExprKind::Error ? value : make(ExprKind::VolatileWrite, types.voidType, range, pointer, value);
    }

    static Expr* place(Expr* expr, SourceRange range) {
        expr->range = range;
        return expr;
    }

    struct Layout {
        uint64_t size;
        uint64_t alignment;
    };
    static uint64_t padded(uint64_t size, uint64_t alignment) {
        return (size + alignment - 1) / alignment * alignment;
    }
    static constexpr uint64_t hugeSize = uint64_t{1} << 60;
    /// Set when a layout was asked for before all fields were known.
    bool sawUnfinished = false;
    /// Size and alignment on 64-bit targets. The test program
    /// layout.cru checks that LLVM agrees.
    Layout layoutOf(const Type* type) {
        switch (type->kind) {
        case TypeKind::Bool: return {1, 1};
        case TypeKind::Integer:
        case TypeKind::Float:
        case TypeKind::Character: return {type->bits / 8u, type->bits / 8u};
        case TypeKind::InterfacePointer:
        case TypeKind::Capturing:
        case TypeKind::Slice: return {16, 8};
        case TypeKind::Array: {
            const Layout element = layoutOf(type->element);
            // Sizes stop growing here, so they cannot overflow.
            const bool isHuge = element.size != 0 && type->length > hugeSize / element.size;
            return {isHuge ? hugeSize : element.size * type->length, element.alignment};
        }
        case TypeKind::Vector: {
            const uint64_t size = std::bit_ceil(type->length * layoutOf(type->element).size);
            return {size, size};
        }
        case TypeKind::Optional: {
            if (type->isNullable()) {
                return {8, 8};
            }
            const Layout value = layoutOf(type->element);
            return {std::min(padded(value.size + 1, value.alignment), hugeSize), value.alignment};
        }
        case TypeKind::Enum: {
            EnumInfo& info = *type->enumeration;
            resolveEnum(info);
            sawUnfinished |= info.state != State::Done;
            if (info.state != State::Done) {
                return {1, 1};
            }
            const uint64_t tag = info.tag->bits / 8u;
            if (!info.hasPayload) {
                return {tag, tag};
            }
            Layout data{0, tag};
            for (const Variant& variant : info.variants) {
                const Layout layout = layoutOf(variant.payload);
                data.size = std::max(data.size, layout.size);
                data.alignment = std::max(data.alignment, layout.alignment);
            }
            const uint64_t size = padded(padded(tag, data.alignment) + data.size, data.alignment);
            return {std::min(size, hugeSize), data.alignment};
        }
        case TypeKind::Result: return layoutOf(std::vector{type->element, type->failure, types.boolean});
        case TypeKind::Void:
        case TypeKind::Never: return {0, 1};
        case TypeKind::Struct: {
            resolveStruct(*type->structure);
            return layoutOf(*type->structure);
        }
        default: return {8, 8};
        }
    }
    Layout layoutOf(StructInfo& info) {
        if (info.isPlaced) {
            return {info.size, info.alignment};
        }
        const bool before = std::exchange(sawUnfinished, info.state != State::Done);
        Layout whole{0, info.alignment};
        for (Field& field : info.fields) {
            Layout layout = layoutOf(field.type);
            if (info.isPacked) {
                layout.alignment = 1;
            }
            field.offset = info.isUnion ? 0 : std::min(padded(whole.size, layout.alignment), hugeSize);
            whole.size = std::min(std::max(whole.size, field.offset + layout.size), hugeSize);
            whole.alignment = std::max(whole.alignment, layout.alignment);
        }
        whole.size = padded(whole.size, whole.alignment);
        if (!sawUnfinished && structsDone && !info.isAbstract) {
            info.isPlaced = true;
            info.size = whole.size;
            info.alignment = whole.alignment;
        }
        sawUnfinished |= before;
        return whole;
    }
    /// The layout of a struct with these fields.
    Layout layoutOf(std::span<const Type* const> fields) {
        Layout result{0, 1};
        for (const Type* field : fields) {
            const Layout layout = layoutOf(field);
            result.size = std::min(padded(result.size, layout.alignment) + layout.size, hugeSize);
            result.alignment = std::max(result.alignment, layout.alignment);
        }
        result.size = padded(result.size, result.alignment);
        return result;
    }

    // ------------------------------------------------------------ operators

    static bool isShift(BinaryOperator op) {
        return op == BinaryOperator::ShiftLeft || op == BinaryOperator::ShiftRight;
    }
    static bool isComparison(BinaryOperator op) {
        return op >= BinaryOperator::Equal && op <= BinaryOperator::GreaterEqual;
    }
    static bool isBitwise(BinaryOperator op) {
        return op == BinaryOperator::BitAnd || op == BinaryOperator::BitOr || op == BinaryOperator::BitXor;
    }
    static bool isWrapping(BinaryOperator op) {
        return op == BinaryOperator::WrapAdd || op == BinaryOperator::WrapSubtract ||
               op == BinaryOperator::WrapMultiply;
    }

    Expr* checkUnary(const UnaryExpr& node, const Type* wanted) {
        const SourceRange range = rangeOf(&node);
        switch (node.op) {
        case UnaryOperator::Try: return checkTry(node, wanted);
        case UnaryOperator::Comptime: {
            const Body outer = enterComptime();
            Expr* value = checkValue(node.operand, wanted);
            if (wanted != nullptr && value->isUntyped) {
                if (Expr* literal = tryCoerce(value, wanted)) {
                    value = literal;
                }
            }
            value = settle(value);
            body = outer;
            value = computeConstant(value, node.operand, "this value");
            if (body.function == nullptr || value->type->isNumber() || value->kind == ExprKind::Error ||
                value->kind == ExprKind::Unknown || value->kind == ExprKind::String) {
                return value;
            }
            // Not every use of it repeats a large value then.
            Expr* place = make(ExprKind::Global, value->type, range);
            place->global = makeGlobal("comptime", value);
            return place;
        }
        case UnaryOperator::Unsafe: {
            const bool outer = std::exchange(body.inUnsafe, true);
            Expr* value = checkValue(node.operand, wanted);
            body.inUnsafe = outer;
            return value;
        }
        case UnaryOperator::Address: return checkAddress(node, false);
        case UnaryOperator::MutableAddress: return checkAddress(node, true);
        case UnaryOperator::Dereference: {
            Expr* pointer = settle(checkValue(node.operand, nullptr));
            if (pointer->type->isError()) {
                return errorExpr(range);
            }
            if (!pointer->type->is(TypeKind::Pointer)) {
                errorWithHint(range, std::format("'*' follows a pointer, and this is {}", withArticle(pointer->type)),
                              pointer->type->isNullable() ? "it can be null; check it first, or use '\?\?'" : "");
                return errorExpr(range);
            }
            if (pointer->type->element->is(TypeKind::Void)) {
                error(range, "a pointer to void has no value; convert it first");
                return errorExpr(range);
            }
            if (isOpaque(pointer->type->element)) {
                error(range, "C hides what is in {}, so only its address can be used", quoted(pointer->type->element));
                return errorExpr(range);
            }
            return make(ExprKind::Dereference, pointer->type->element, range, pointer);
        }
        default: break;
        }

        Expr* value = checkValue(node.operand, wanted);
        const Type* type = value->type;
        if (type->isError()) {
            return errorExpr(range);
        }
        const Type* lane = laneOf(type);
        const bool valid = node.op == UnaryOperator::Negate       ? isNumeric(lane)
                           : node.op == UnaryOperator::Complement ? isIntegral(lane)
                                                                  : lane->is(TypeKind::Bool);
        if (!valid) {
            error(range, "'{}' does not work on {}", spelling(node.op),
                  value->isUntyped ? describeLiteral(value) : quoted(type));
            return errorExpr(range);
        }
        if (node.op == UnaryOperator::Negate && isAbstract(lane) && !isReal(lane)) {
            errorWithHint(range, std::format("{} may have no negative numbers", quoted(type)),
                          "subtract from 0, which traps if there are none");
            return errorExpr(range);
        }
        if (node.op == UnaryOperator::Negate && lane->is(TypeKind::Integer) && !value->isUntyped && !lane->isSigned) {
            errorWithHint(range, std::format("{} cannot be negative", withArticle(type)),
                          "write '0 -% x' for the bit pattern");
            return errorExpr(range);
        }
        if (value->kind == ExprKind::Integer) {
            APSInt number = *value->integer;
            if (node.op == UnaryOperator::Not) {
                return booleanExpr(!number.getBoolValue(), range);
            }
            if (node.op == UnaryOperator::Complement) {
                number = APSInt(~number, number.isUnsigned());
            } else if (!value->isUntyped && number.isMinSignedValue()) {
                error(range, "the result does not fit in {}", quoted(type));
                return errorExpr(range);
            } else {
                number = APSInt(-static_cast<const APInt&>(number), number.isUnsigned());
            }
            Expr* result = integerExpr(number, type, range);
            result->isUntyped = value->isUntyped;
            return result;
        }
        if (value->kind == ExprKind::Float) {
            APFloat number = *value->real;
            number.changeSign();
            Expr* result = realExpr(number, type, range);
            result->isUntyped = value->isUntyped;
            result->text = value->text;
            return result;
        }
        Expr* result = make(ExprKind::Unary, type, range, value);
        result->unary = node.op;
        return result;
    }

    Expr* checkAddress(const UnaryExpr& node, bool isMutable) {
        const SourceRange range = rangeOf(&node);
        if (const auto* slice = as<SliceExpr>(node.operand)) {
            if (!isMutable) {
                errorWithHint(range, "a slice is already an address", "leave out '&'");
                return errorExpr(range);
            }
            return checkSlice(*slice, true);
        }
        Expr* value = settle(checkPlace(node.operand));
        if (value->type->isError()) {
            return errorExpr(range);
        }
        if (!isPlace(value)) {
            errorWithHint(range, "this is a temporary value and has no address", "store it in a variable first");
            return errorExpr(range);
        }
        if ((isMutable && !requireMutable(value, "take a mutable address of")) || !requireAligned(value)) {
            return errorExpr(range);
        }
        return make(ExprKind::Address, types.pointer(value->type, isMutable), range, value);
    }

    /// Whether an expression is `.Name` or `.Name(...)`.
    static bool needsType(const Node* node) {
        const auto* call = as<CallExpr>(node);
        return as<VariantExpr>(call != nullptr ? call->callee : node) != nullptr;
    }

    Expr* checkBinary(const BinaryExpr& node, const Type* wanted) {
        const SourceRange range = rangeOf(&node);
        switch (node.op) {
        case BinaryOperator::And:
        case BinaryOperator::Or: {
            Expr* left = checkCondition(node.left);
            const ConditionFacts facts = factsOf(left);
            const bool isAnd = node.op == BinaryOperator::And;
            const Facts before = body.present;
            const bool reachable = body.isReachable;
            body.present = unite(before, isAnd ? facts.whenTrue : facts.whenFalse);
            Expr* right = checkCondition(node.right);
            // The right side may not run, so nothing it does is certain.
            body.present = before;
            body.isReachable = reachable;
            if (left->kind == ExprKind::Error || right->kind == ExprKind::Error) {
                return errorExpr(range);
            }
            return make(isAnd ? ExprKind::And : ExprKind::Or, types.boolean, range, left, right);
        }
        case BinaryOperator::Coalesce: return checkCoalesce(node, wanted);
        default: break;
        }
        const Type* operand = isComparison(node.op) ? nullptr : wanted;
        if (isComparison(node.op) && needsType(node.left) && !needsType(node.right)) {
            Expr* right = checkValue(node.right, nullptr);
            return binaryOperation(node.op, checkValue(node.left, right->type), right, range);
        }
        Expr* left = checkValue(node.left, operand);
        const Type* other = isShift(node.op) ? nullptr : needsType(node.right) || left->type->is(TypeKind::Vector) ? left->type : operand;
        Expr* right = checkValue(node.right, other);
        return binaryOperation(node.op, left, right, range);
    }

    Expr* binaryOperation(BinaryOperator op, Expr* left, Expr* right, SourceRange range) {
        if (left->type->isError() || right->type->isError()) {
            return errorExpr(range);
        }
        if (isShift(op)) {
            return shift(op, left, right, range);
        }
        const bool isNullTest = left->kind == ExprKind::Null || right->kind == ExprKind::Null;
        if (isNullTest) {
            Expr*& other = left->kind == ExprKind::Null ? right : left;
            Expr*& null = left->kind == ExprKind::Null ? left : right;
            if ((op != BinaryOperator::Equal && op != BinaryOperator::NotEqual) ||
                other->kind == ExprKind::Null) {
                error(range, "'null' can only be compared with an optional, using '==' or '!='");
                return errorExpr(range);
            }
            other = settle(other);
            if (!other->type->is(TypeKind::Optional)) {
                error(other->range, "this can never be null, because its type is {}", quoted(other->type));
                return errorExpr(range);
            }
            null = make(ExprKind::Null, other->type, null->range);
        } else if (left->type->is(TypeKind::Vector) != right->type->is(TypeKind::Vector)) {
            // The number goes with every element.
            Expr*& number = left->type->is(TypeKind::Vector) ? right : left;
            const Type* vector = left->type->is(TypeKind::Vector) ? left->type : right->type;
            if (!number->isUntyped && !isNumeric(number->type) && !number->type->is(TypeKind::Bool)) {
                error(range, "{} and {} do not mix", quoted(left->type), quoted(right->type));
                return errorExpr(range);
            }
            number = coerce(number, vector->element);
            if (number->kind == ExprKind::Error) {
                return number;
            }
            number = make(ExprKind::Fill, vector, number->range, number);
        } else if (left->isUntyped && right->isUntyped) {
            return literalOperation(op, left, right, range);
        } else if (!unify(left, right)) {
            return errorExpr(range);
        }

        const Type* type = left->type;
        const bool isEquality = op == BinaryOperator::Equal || op == BinaryOperator::NotEqual;
        const Type* lane = laneOf(type);
        const bool isInteger = isIntegral(lane);
        const bool isNumber = isNumeric(lane);
        if (type->is(TypeKind::Vector) && isComparison(op) && !isEquality) {
            errorWithHint(range, std::format("'{}' gives one bool, and a vector has several elements", spelling(op)),
                          "'std.vectors' compares each of them");
            return errorExpr(range);
        }
        const bool valid = isNullTest                ? true
                           : isEquality              ? isComparable(type)
                           : isComparison(op)        ? isNumber || type->is(TypeKind::Character)
                           : isBitwise(op)           ? isInteger || lane->is(TypeKind::Bool)
                           : isWrapping(op)          ? isInteger
                           : op == BinaryOperator::Subtract
                               ? isNumber || type->is(TypeKind::Character)
                               : isNumber;
        if (!valid) {
            error(range, "'{}' does not work on {}", spelling(op), quoted(type));
            return errorExpr(range);
        }
        const Type* resultType = isComparison(op) ? types.boolean : type;
        if (type->is(TypeKind::Character) && !isComparison(op)) {
            // The distance between two characters is a number.
            resultType = types.find(type->bits == 8 ? "uint8" : type->bits == 16 ? "uint16" : "uint32");
        }
        if (left->kind == ExprKind::Integer && right->kind == ExprKind::Integer) {
            return foldIntegers(op, *left->integer, *right->integer, resultType, range);
        }
        const Expr* divisor = right->kind == ExprKind::Fill ? right->a : right;
        if ((op == BinaryOperator::Divide || op == BinaryOperator::Remainder) &&
            divisor->kind == ExprKind::Integer && divisor->integer->isZero()) {
            error(right->range, "this divides by zero");
            return errorExpr(range);
        }
        Expr* result = make(ExprKind::Binary, resultType, range, left, right);
        result->binary = op;
        return result;
    }

    Expr* shift(BinaryOperator op, Expr* left, Expr* right, SourceRange range) {
        const bool isLiteral = left->isUntyped && right->isUntyped;
        if (!isLiteral) {
            left = settle(left);
        }
        right = settle(right);
        if (left->kind == ExprKind::Error || right->kind == ExprKind::Error) {
            return errorExpr(range);
        }
        const Type* lane = laneOf(left->type);
        const Type* count = laneOf(right->type);
        if (right->type->is(TypeKind::Vector) && (!left->type->is(TypeKind::Vector) || left->type->length != right->type->length)) {
            error(range, "{} and {} do not mix", quoted(left->type), quoted(right->type));
            return errorExpr(range);
        }
        if (!isIntegral(lane) || left->kind == ExprKind::Float || !isIntegral(count)) {
            error(range, "'{}' works on integers", spelling(op));
            return errorExpr(range);
        }
        const unsigned width = isLiteral ? 128 : isAbstract(lane) ? 8 : lane->bits;
        if (right->kind == ExprKind::Integer) {
            if (right->integer->isNegative() || right->integer->getActiveBits() > 32 ||
                right->integer->getZExtValue() >= width) {
                error(right->range, "a shift of a {}-bit value must be less than {}", width, width);
                return errorExpr(range);
            }
            if (left->kind == ExprKind::Integer) {
                const auto places = static_cast<unsigned>(right->integer->getZExtValue());
                const APSInt& value = *left->integer;
                const APSInt result = op == BinaryOperator::ShiftLeft ? value << places : value >> places;
                Expr* expr = integerExpr(result, left->type, range);
                expr->isUntyped = isLiteral;
                if (isLiteral && result.getSignificantBits() > 129) {
                    error(range, "no integer type can hold the result");
                    return errorExpr(range);
                }
                return expr;
            }
        }
        Expr* result = make(ExprKind::Binary, left->type, range, left, right);
        result->binary = op;
        return result;
    }

    Expr* literalOperation(BinaryOperator op, Expr* left, Expr* right, SourceRange range) {
        const bool characters = left->type->is(TypeKind::Character) || right->type->is(TypeKind::Character);
        if (characters) {
            if (!unify(left, right)) {
                return errorExpr(range);
            }
            return binaryOperation(op, left, right, range);
        }
        if (left->kind == ExprKind::Integer && right->kind == ExprKind::Integer) {
            const Type* const natural = left->natural == right->natural ? left->natural : nullptr;
            Expr* result = foldIntegers(op, *left->integer, *right->integer,
                                        isComparison(op) ? types.boolean : types.int32, range, true);
            if (result->kind == ExprKind::Integer && !isComparison(op)) {
                result->isUntyped = true;
                const bool keeps = natural != nullptr && fits(*result->integer, natural);
                result->natural = keeps ? natural : nullptr;
                if (result->integer->getSignificantBits() > 129) {
                    error(range, "no integer type can hold the result");
                    return errorExpr(range);
                }
            }
            return result;
        }
        if (left->kind == ExprKind::Integer) {
            left = asReal(left);
        }
        if (right->kind == ExprKind::Integer) {
            right = asReal(right);
        }
        APFloat value = *left->real;
        const APFloat& other = *right->real;
        constexpr auto rounding = APFloat::rmNearestTiesToEven;
        using enum BinaryOperator;
        switch (op) {
        case Add: value.add(other, rounding); break;
        case Subtract: value.subtract(other, rounding); break;
        case Multiply: value.multiply(other, rounding); break;
        case Divide: value.divide(other, rounding); break;
        case Remainder: value.mod(other); break;
        case Equal: return booleanExpr(value == other, range);
        case NotEqual: return booleanExpr(value != other, range);
        case Less: return booleanExpr(value < other, range);
        case LessEqual: return booleanExpr(value <= other, range);
        case Greater: return booleanExpr(value > other, range);
        case GreaterEqual: return booleanExpr(value >= other, range);
        default:
            error(range, "'{}' does not work on numbers with a fraction", spelling(op));
            return errorExpr(range);
        }
        if (!value.isFinite()) {
            error(range, "this has no finite result");
            return errorExpr(range);
        }
        Expr* result = realExpr(value, types.float64, range);
        result->isUntyped = true;
        return result;
    }

    /// Computes with two constants, and reports a result that does not fit.
    Expr* foldIntegers(BinaryOperator op, const APSInt& left, const APSInt& right, const Type* type,
                       SourceRange range, bool isLiteral = false) {
        using enum BinaryOperator;
        bool overflow = false;
        APInt value;
        const bool isSigned = left.isSigned();
        switch (op) {
        case Equal: return booleanExpr(left == right, range);
        case NotEqual: return booleanExpr(left != right, range);
        case Less: return booleanExpr(left < right, range);
        case LessEqual: return booleanExpr(left <= right, range);
        case Greater: return booleanExpr(left > right, range);
        case GreaterEqual: return booleanExpr(left >= right, range);
        case Add: value = isSigned ? left.sadd_ov(right, overflow) : left.uadd_ov(right, overflow); break;
        case Subtract: value = isSigned ? left.ssub_ov(right, overflow) : left.usub_ov(right, overflow); break;
        case Multiply: value = isSigned ? left.smul_ov(right, overflow) : left.umul_ov(right, overflow); break;
        case WrapAdd: value = static_cast<const APInt&>(left) + right; break;
        case WrapSubtract: value = static_cast<const APInt&>(left) - right; break;
        case WrapMultiply: value = static_cast<const APInt&>(left) * right; break;
        case BitAnd: value = static_cast<const APInt&>(left) & right; break;
        case BitOr: value = static_cast<const APInt&>(left) | right; break;
        case BitXor: value = static_cast<const APInt&>(left) ^ right; break;
        case Divide:
        case Remainder:
            if (right.isZero()) {
                error(range, "this divides by zero");
                return errorExpr(range);
            }
            if (op == Divide) {
                value = isSigned ? left.sdiv_ov(right, overflow) : left.udiv(right);
            } else {
                value = isSigned ? left.srem(right) : left.urem(right);
            }
            break;
        default: return errorExpr(range);
        }
        if (isWrapping(op) && isLiteral) {
            errorWithHint(range, std::format("'{}' needs a type to wrap around in", spelling(op)),
                          "use a variable with a type");
            return errorExpr(range);
        }
        if (overflow) {
            error(range, "the result does not fit in {}", quoted(type));
            return errorExpr(range);
        }
        return integerExpr(APSInt(value, !isSigned), type, range);
    }

    /// Whether '==' works on a type.
    bool isComparable(const Type* type) {
        std::set<const Type*> visited;
        return isComparable(type, visited);
    }
    bool isComparable(const Type* type, std::set<const Type*>& visited) {
        switch (type->kind) {
        case TypeKind::Bool:
        case TypeKind::Integer:
        case TypeKind::Float:
        case TypeKind::Character:
        case TypeKind::Pointer: return true;
        case TypeKind::Parameter: return hasInterface(*type->info, "Equatable");
        case TypeKind::Slice:
        case TypeKind::Array:
        case TypeKind::Vector:
        case TypeKind::Optional: return isComparable(type->element, visited);
        case TypeKind::Struct:
            resolveStruct(*type->structure);
            if (!type->structure->hidden.empty() ||
                std::ranges::any_of(type->structure->fields, &Field::isShared)) {
                return false;
            }
            // A slice in a struct may lead back to that struct.
            return !visited.insert(type).second ||
                   std::ranges::all_of(type->structure->fields, [&](const Field& field) {
                       return isComparable(field.type, visited);
                   });
        case TypeKind::Enum:
            resolveEnum(*type->enumeration);
            return !visited.insert(type).second ||
                   std::ranges::all_of(type->enumeration->variants, [&](const Variant& variant) {
                       return std::ranges::all_of(variant.payload, [&](const Type* data) {
                           return isComparable(data, visited);
                       });
                   });
        default: return false;
        }
    }

    /// Checks two branches of which only one runs, and joins what they prove.
    template <typename First, typename Second>
    void checkBranches(const ConditionFacts& facts, First first, Second second) {
        const Facts before = body.present;
        const bool reachable = body.isReachable;
        body.present = unite(before, facts.whenTrue);
        first();
        const bool firstReachable = body.isReachable;
        const Facts firstPresent = body.present;
        body.isReachable = reachable;
        body.present = unite(before, facts.whenFalse);
        second();
        joinBranches(firstReachable, firstPresent);
    }

    Expr* checkCoalesce(const BinaryExpr& node, const Type* wanted) {
        const SourceRange range = rangeOf(&node);
        Expr* left = settle(checkPlace(node.left));
        const Type* type = left->type;
        if (left->kind == ExprKind::Null || (!type->isError() && !type->is(TypeKind::Optional))) {
            error(left->range, "'\?\?' needs an optional on its left, and this can never be null");
            checkValue(node.right, wanted);
            return errorExpr(range);
        }
        Expr* right = nullptr;
        const Type* inner = type->isError() ? nullptr : type->element;
        checkBranches({}, [] {}, [&] { right = checkValue(node.right, inner); });
        if (type->isError() || right->type->isError()) {
            return errorExpr(range);
        }
        // `a ?? b` is an optional again when b is one.
        Expr* value = right->kind != ExprKind::Null ? tryCoerce(right, inner) : nullptr;
        if (value == nullptr && !right->isUntyped) {
            value = tryCoerce(right, type);
        }
        if (value == nullptr) {
            value = coerce(right, inner);
        }
        if (value->kind == ExprKind::Error) {
            return errorExpr(range);
        }
        return make(ExprKind::Coalesce, value->type, range, left, value);
    }

    Expr* checkIfExpr(const IfExpr& node, const Type* wanted) {
        const SourceRange range = rangeOf(&node);
        Expr* condition = checkCondition(node.condition);
        Expr* thenValue = nullptr;
        Expr* elseValue = nullptr;
        checkBranches(
            factsOf(condition), [&] { thenValue = checkValue(node.thenValue, wanted); },
            [&] { elseValue = checkValue(node.elseValue, wanted); });
        if (condition->kind == ExprKind::Error || thenValue->type->isError() || elseValue->type->isError()) {
            return errorExpr(range);
        }
        if (wanted != nullptr && !wanted->is(TypeKind::Void)) {
            // Each branch may convert on its own when the target is known.
            Expr* first = tryCoerce(thenValue, wanted);
            Expr* second = tryCoerce(elseValue, wanted);
            if (first != nullptr && second != nullptr) {
                thenValue = first;
                elseValue = second;
            }
        }
        if (thenValue->type->is(TypeKind::Void) || elseValue->type->is(TypeKind::Void)) {
            error(range, "both branches must give a value");
            return errorExpr(range);
        }
        if (thenValue->kind == ExprKind::Null && elseValue->kind == ExprKind::Null &&
            thenValue->type == elseValue->type) {
            return thenValue;
        }
        if (thenValue->kind == ExprKind::Null || elseValue->kind == ExprKind::Null) {
            Expr*& other = thenValue->kind == ExprKind::Null ? elseValue : thenValue;
            Expr*& null = thenValue->kind == ExprKind::Null ? thenValue : elseValue;
            other = settle(other);
            if (other->kind == ExprKind::Error) {
                return errorExpr(range);
            }
            const Type* type = other->type->is(TypeKind::Optional) ? other->type : types.optional(other->type);
            other = coerce(other, type);
            null = coerce(null, type);
        } else if (thenValue->type != elseValue->type || thenValue->isUntyped || elseValue->isUntyped) {
            if (!unify(thenValue, elseValue)) {
                return errorExpr(range);
            }
        }
        Expr* result = make(ExprKind::If, thenValue->type, range, condition, thenValue);
        result->c = elseValue;
        return result;
    }

    // ------------------------------------------------------------ compound values

    Expr* checkArray(const ArrayLiteral& node, const Type* wanted) {
        const SourceRange range = rangeOf(&node);
        const Type* element = wanted != nullptr && (wanted->isRow() || wanted->is(TypeKind::Slice))
                                  ? wanted->element
                                  : nullptr;
        if (wanted != nullptr && wanted->isError() && node.elements.empty()) {
            return errorExpr(range);
        }
        if (node.elements.empty() && wanted != nullptr && wanted->is(TypeKind::Slice)) {
            Expr* slice = listExpr(element, {});
            slice->type = wanted;
            return place(slice, range);
        }
        if (node.elements.empty() && element == nullptr) {
            errorWithHint(range, "the type of this empty array is not known", "write the type of the variable");
            return errorExpr(range);
        }
        std::vector<Expr*> items;
        bool good = true;
        for (const Node* item : node.elements) {
            Expr* value = checkValue(item, element);
            if (element == nullptr) {
                value = settle(value);
                if (value->kind == ExprKind::Null) {
                    error(value->range, "the type of 'null' is not known here");
                    return errorExpr(range);
                }
                element = value->type;
            }
            value = coerce(value, element);
            good &= value->kind != ExprKind::Error;
            items.push_back(value);
        }
        if (!good || element->isError()) {
            return errorExpr(range);
        }
        if (element->is(TypeKind::Void) || element->is(TypeKind::Never)) {
            error(range, "an array holds values");
            return errorExpr(range);
        }
        const bool isVector = wanted != nullptr && wanted->is(TypeKind::Vector) && wanted->length == items.size();
        Expr* array = make(ExprKind::Array, isVector ? wanted : types.array(element, items.size()), range);
        array->items = program.arena.copy(items);
        return array;
    }

    Expr* checkFill(const ArrayFill& node, const Type* wanted) {
        const SourceRange range = rangeOf(&node);
        const Type* element = wanted != nullptr && (wanted->isRow() || wanted->is(TypeKind::Slice)) ? wanted->element : nullptr;
        Expr* value = checkValue(node.value, element);
        value = element != nullptr ? coerce(value, element) : settle(value);
        const std::optional<uint64_t> length = arrayLength(node.count);
        if (value->kind == ExprKind::Error || !length) {
            return errorExpr(range);
        }
        if (value->kind == ExprKind::Null && value->type->element->is(TypeKind::Void)) {
            error(value->range, "the type of 'null' is not known here");
            return errorExpr(range);
        }
        if (value->type->is(TypeKind::Void) || value->type->is(TypeKind::Never)) {
            error(value->range, "an array holds values");
            return errorExpr(range);
        }
        const bool isVector = wanted != nullptr && wanted->is(TypeKind::Vector) && wanted->length == *length;
        const Type* type = isVector ? wanted : types.array(value->type, *length);
        if (!checkArraySize(type, range)) {
            return errorExpr(range);
        }
        return make(ExprKind::Fill, type, range, value);
    }

    /// Whether zero bytes are a value of a type from C.
    static bool allowsZero(const Type* type) {
        while (type->is(TypeKind::Array)) {
            type = type->element;
        }
        if (type->is(TypeKind::Struct)) {
            return std::ranges::all_of(type->structure->fields,
                                       [](const Field& field) { return field.isShared || allowsZero(field.type); });
        }
        return !type->is(TypeKind::Pointer) && !type->isCallable();
    }

    Expr* checkStruct(const StructLiteral& node) {
        const SourceRange range = rangeOf(&node);
        const Type* type = resolveType(node.type);
        if (!type->is(TypeKind::Struct)) {
            if (!type->isError()) {
                error(rangeOf(node.type), "{} is not a struct", quoted(type));
            }
            for (const FieldValue& field : node.fields) {
                checkValue(field.value, nullptr);
            }
            return errorExpr(range);
        }
        resolveStruct(*type->structure);
        if (type->structure->state != State::Done) {
            error(range, "the fields of '{}' depend on this value", type->name);
            return errorExpr(range);
        }
        checkFieldDefaults(*type->structure);
        const List<Field> fields = type->structure->fields;
        std::vector<Expr*> given(fields.size(), nullptr);
        bool good = true;
        for (const FieldValue& item : node.fields) {
            if (isSuggested(item.name)) {
                suggestFields(*type->structure, Suggestions::Place::Field);
            }
            const auto found = std::ranges::find(fields, item.name.text, &Field::name);
            if (found == fields.end()) {
                if (const auto hidden = type->structure->hidden.find(item.name.text);
                    hidden != type->structure->hidden.end()) {
                    error(rangeOf(item.name), "the field '{}' cannot be used: {}", item.name.text, hidden->second);
                } else if (item.name) {
                    error(rangeOf(item.name), "'{}' has no field '{}'", type->name, item.name.text);
                }
                checkValue(item.value, nullptr);
                good = false;
                continue;
            }
            const auto index = static_cast<size_t>(found - fields.begin());
            noteField(item.name, *found, *type->structure);
            checkAccess(found->isPublic, *type->structure, item.name);
            Expr* value = coerce(checkValue(item.value, found->type), found->type);
            if (given[index] != nullptr) {
                error(rangeOf(item.name), "the field '{}' is given twice", item.name.text);
                good = false;
            }
            if (!checkBits(*found, value)) {
                good = false;
            }
            const auto firstBit = [](const Field& field) { return field.offset * 8 + field.firstBit; };
            const auto endBit = [&](const Field& field) {
                return firstBit(field) + (field.bitCount != 0 ? field.bitCount : layoutOf(field.type).size * 8);
            };
            for (size_t i = 0; found->isShared && i < fields.size(); ++i) {
                if (given[i] != nullptr && i != index && firstBit(fields[i]) < endBit(*found) && firstBit(*found) < endBit(fields[i])) {
                    error(rangeOf(item.name), "'{}' and '{}' share the same memory, so only one can be given",
                          fields[i].name, found->name);
                    good = false;
                    break;
                }
            }
            given[index] = value;
            good &= value->kind != ExprKind::Error;
        }
        for (size_t i = 0; i < fields.size(); ++i) {
            if (given[i] == nullptr) {
                if (type->structure->isUnion && !type->structure->isForeign) {
                    if (good && std::ranges::none_of(given, [](const Expr* each) { return each != nullptr; })) {
                        error(range, "one of the fields of '{}' needs a value", type->name);
                        good = false;
                    }
                    continue;
                }
                if (type->structure->isForeign && (fields[i].isShared || allowsZero(fields[i].type))) {
                    continue;
                }
                given[i] = fields[i].defaultValue;
                if (given[i] == nullptr && noted != nullptr && (fields[i].isPublic || type->structure->module == module)) {
                    std::vector<std::string>& missing = noted->missing[{module, range.begin}];
                    if (std::string text = std::format("{} = {},", fields[i].name, emptyValue(fields[i].type)); std::ranges::find(missing, text) == missing.end()) {
                        missing.push_back(std::move(text));
                    }
                }
                if (given[i] == nullptr && good) {
                    const bool isBusy = type->structure->defaults == State::Busy;
                    const bool isHidden = !fields[i].isPublic && type->structure->module != module;
                    errorWithHint(range, std::format("the field '{}' needs a value", fields[i].name),
                                  isHidden ? "it is private to another module, which must make this value"
                                  : isBusy ? "the defaults of this struct are not known yet here" : "");
                    good = false;
                }
            }
        }
        if (!good) {
            return errorExpr(range);
        }
        Expr* value = make(ExprKind::Struct, type, range);
        value->items = program.arena.copy(given);
        return value;
    }
};

} // namespace

void check(ModuleSet& set, Headers& headers, Program& program, Index* index) {
    // Code that runs while compiling may call functions much deeper than the
    // stack of the main thread allows. The rest is for the checker itself.
    constexpr unsigned size = 256u << 20;
    llvm::thread thread(std::optional<unsigned>(size), [&] {
        program.stackStart = stackAddress();
        program.stackSize = size / 4 * 3;
        Checker(set, headers, program, index).run();
    });
    thread.join();
}

} // namespace crucio
