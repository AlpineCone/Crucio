#include "c/Headers.h"

#include "c/Calls.h"

#include "backend/CodeGenerator.h"
#include "text/CommentText.h"

#include <clang/AST/ASTConsumer.h>
#include <clang/AST/ASTContext.h>
#include <clang/AST/Attr.h>
#include <clang/AST/Decl.h>
#include <clang/AST/Expr.h>
#include <clang/AST/RecordLayout.h>
#include <clang/Basic/SourceManager.h>
#include <clang/Basic/TargetInfo.h>
#include <clang/CodeGen/CodeGenAction.h>
#include <clang/Frontend/CompilerInstance.h>
#include <clang/Frontend/FrontendActions.h>
#include <clang/Frontend/TextDiagnosticPrinter.h>
#include <clang/Lex/PPCallbacks.h>
#include <clang/Lex/Pragma.h>
#include <clang/Lex/Preprocessor.h>
#include <llvm/Support/raw_ostream.h>

#include <algorithm>
#include <bit>
#include <format>
#include <set>
#include <unordered_map>

namespace crucio {

namespace {

using clang::QualType;

/// What the names of the types start with that tell what a macro is.
constexpr std::string_view probePrefix = "crucioProbe_";
constexpr const char* probePragma = "crucio_probe_macros";

/// Arithmetic on literals happens in this width.
constexpr unsigned literalBits = 256;

} // namespace

class Headers::Reader {
public:
    Reader(const COptions& options, Program& program) : options(options), program(program), types(program.types) {}

    void addNamesInText(std::string_view text);
    void read(ModuleSet& set);
    std::optional<CSymbol> find(const Module& header, std::string_view name);
    std::optional<Description> describe(const Module& header, std::string_view name);
    /// A struct, union or enum with everything in it.
    std::string insideOf(const clang::TagDecl& definition, const std::string& name, const clang::PrintingPolicy& policy,
                         const std::function<std::string(const clang::Decl*)>& commentOf);
    std::vector<std::string> list(const Module& header);
    std::unique_ptr<llvm::Module> makeBridges(llvm::LLVMContext& context, bool isOptimized, const std::string& more,
                                              bool usesHeaders, std::string& problem);

private:
    struct Diagnostics;
    struct Includes;
    struct Probe;
    struct Action;

    const COptions options;
    Program& program;
    TypeTable& types;

    std::string imports; ///< A C file that includes all headers.
    std::vector<Module*> roots; ///< The header on each line of it.
    std::set<std::string, std::less<>> wantedNames; ///< Every name that follows a dot in the program.
    std::map<const Module*, std::string> problems; ///< The first error in each header.

    std::unique_ptr<clang::DiagnosticConsumer> consumer;
    std::unique_ptr<clang::CompilerInstance> compiler;
    std::unique_ptr<clang::FrontendAction> action;
    bool isRead = false;

    struct Names {
        clang::NamedDecl* ordinary = nullptr;
        clang::TagDecl* tag = nullptr; ///< A struct, union or enum.
        const clang::TypedefDecl* probe = nullptr;
    };
    std::unordered_map<std::string_view, Names> names;
    std::map<const clang::FileEntry*, std::set<const clang::FileEntry*>> includes;
    std::map<const Module*, const clang::FileEntry*> files;
    std::map<const Module*, std::set<const clang::FileEntry*>> reachable;

    std::map<const clang::Decl*, CSymbol> symbols;
    std::map<const clang::RecordDecl*, StructInfo*> records;
    std::vector<const clang::FunctionDecl*> bridged;
    Module* current = nullptr; ///< The header that a name is looked up in.

    clang::ASTContext& ast() { return compiler->getASTContext(); }

    static std::string_view view(llvm::StringRef text) { return {text.data(), text.size()}; }

    // ------------------------------------------------------------ reading

    /// The line of the import that brought a place in a header.
    std::optional<size_t> importOf(const clang::SourceManager& manager, clang::SourceLocation place) const {
        if (place.isInvalid()) {
            return std::nullopt;
        }
        place = manager.getExpansionLoc(place);
        while (manager.getFileID(place) != manager.getMainFileID()) {
            place = manager.getIncludeLoc(manager.getFileID(place));
            if (place.isInvalid()) {
                return std::nullopt;
            }
        }
        const size_t line = manager.getSpellingLineNumber(place) - 1;
        return line < roots.size() ? std::optional(line) : std::nullopt;
    }

    void index() {
        for (clang::Decl* decl : ast().getTranslationUnitDecl()->decls()) {
            if (auto* tag = llvm::dyn_cast<clang::TagDecl>(decl)) {
                if (tag->getIdentifier() != nullptr) {
                    names[view(tag->getName())].tag = tag;
                }
                if (const auto* list = llvm::dyn_cast<clang::EnumDecl>(tag)) {
                    for (clang::EnumConstantDecl* item : list->enumerators()) {
                        names[view(item->getName())].ordinary = item;
                    }
                }
            } else if (auto* named = llvm::dyn_cast<clang::NamedDecl>(decl);
                       named != nullptr && named->getIdentifier() != nullptr) {
                const std::string_view name = view(named->getName());
                if (name.starts_with(probePrefix)) {
                    names[name.substr(probePrefix.size())].probe = llvm::dyn_cast<clang::TypedefDecl>(named);
                } else {
                    names[name].ordinary = named;
                }
            }
        }
    }

    /// Whether a header is, or includes, the file with this place.
    bool isReachable(const Module& header, clang::SourceLocation place) {
        const clang::SourceManager& manager = ast().getSourceManager();
        const auto file = manager.getFileEntryRefForID(manager.getFileID(manager.getExpansionLoc(place)));
        if (!file) {
            return false;
        }
        auto& all = reachable[&header];
        if (all.empty()) {
            std::vector<const clang::FileEntry*> pending = {files[&header]};
            while (!pending.empty()) {
                const clang::FileEntry* next = pending.back();
                pending.pop_back();
                if (all.insert(next).second) {
                    pending.insert(pending.end(), includes[next].begin(), includes[next].end());
                }
            }
        }
        return all.contains(&file->getFileEntry());
    }
    bool isReachable(const Module& header, const clang::Decl* decl) {
        return decl != nullptr && std::ranges::any_of(decl->redecls(), [&](const clang::Decl* one) {
                   return isReachable(header, one->getLocation());
               });
    }

    // ------------------------------------------------------------ types

    /// The type that stands for one of C. Null if there is none, and then
    /// `problem` says why.
    const Type* map(QualType type, std::string& problem) {
        if (const Type* known = sizeType(type)) {
            return known;
        }
        const bool isNonNull = type->getNullability() == clang::NullabilityKind::NonNull;
        type = type.getCanonicalType().getUnqualifiedType();
        const auto fail = [&](std::string_view reason) {
            problem = reason;
            return nullptr;
        };
        if (const auto* builtin = llvm::dyn_cast<clang::BuiltinType>(type)) {
            return mapBuiltin(*builtin, problem);
        }
        if (type->isPointerType()) {
            const Type* target = mapPointee(type->getPointeeType(), problem);
            return target == nullptr || isNonNull ? target : types.optional(target);
        }
        if (const auto* array = ast().getAsConstantArrayType(type)) {
            const Type* element = map(array->getElementType(), problem);
            return element != nullptr ? types.array(element, array->getZExtSize()) : nullptr;
        }
        if (const auto* list = type->getAs<clang::EnumType>()) {
            const clang::EnumDecl* decl = list->getDecl()->getDefinitionOrSelf();
            const QualType integer = decl->getIntegerType();
            return integer.isNull() ? types.int32 : map(integer, problem);
        }
        if (const auto* record = type->getAsRecordDecl()) {
            StructInfo& info = structOf(*record);
            if (info.isOpaque) {
                return fail(info.hidden.empty() ? "the header does not say what is in it"
                                                : std::string_view(info.hidden.begin()->second));
            }
            return info.type;
        }
        if (type->isArrayType()) {
            return fail("it is an array without a length");
        }
        if (type->isAtomicType()) {
            return fail("atomic types from C are not supported yet");
        }
        if (const auto* vector = type->getAs<clang::VectorType>()) {
            const Type* element = map(vector->getElementType(), problem);
            if (element == nullptr) {
                return nullptr;
            }
            if (element->isNumber() && vector->getNumElements() <= 256) {
                const Type* made = types.vector(element, vector->getNumElements());
                if (layoutOf(made).size == static_cast<uint64_t>(ast().getTypeSizeInChars(type).getQuantity())) {
                    return made;
                }
            }
            return fail("there is no vector like it here");
        }
        return fail(std::format("there is no type like '{}'", type.getAsString()));
    }

    /// `size_t` and similar, which have types of their own here.
    const Type* sizeType(QualType type) {
        while (const auto* alias = type->getAs<clang::TypedefType>()) {
            const llvm::StringRef name = alias->getDecl()->getName();
            if (name == "size_t" || name == "uintptr_t") {
                return types.usize;
            }
            if (name == "ptrdiff_t" || name == "ssize_t" || name == "intptr_t") {
                return types.isize;
            }
            type = alias->getDecl()->getUnderlyingType();
        }
        return nullptr;
    }

    const Type* mapBuiltin(const clang::BuiltinType& type, std::string& problem) {
        using clang::BuiltinType;
        switch (type.getKind()) {
        case BuiltinType::Void: return types.voidType;
        case BuiltinType::Bool: return types.boolean;
        case BuiltinType::Char_S:
        case BuiltinType::Char_U:
        case BuiltinType::Char8: return types.char8;
        case BuiltinType::Char16: return types.find("char16");
        case BuiltinType::Char32: return types.char32;
        default: break;
        }
        const uint64_t bits = ast().getTypeSize(&type);
        if (type.isInteger()) {
            return types.find(std::format("{}int{}", type.isSignedInteger() ? "" : "u", bits));
        }
        if (type.isFloatingPoint()) {
            const llvm::fltSemantics& semantics = ast().getFloatTypeSemantics(QualType(&type, 0));
            if (&semantics == &llvm::APFloat::IEEEhalf() || &semantics == &llvm::APFloat::IEEEsingle() ||
                &semantics == &llvm::APFloat::IEEEdouble() || &semantics == &llvm::APFloat::IEEEquad()) {
                return types.find(std::format("float{}", bits));
            }
            problem = "the 'long double' of this system has no type here";
            return nullptr;
        }
        problem = "it has a type that exists only in C";
        return nullptr;
    }

    /// What a pointer leads to: a pointer type, or a function type.
    const Type* mapPointee(QualType target, std::string& problem) {
        if (const auto* function = target->getAs<clang::FunctionType>()) {
            return mapFunction(*function, problem);
        }
        const bool isMutable = !target.isConstQualified();
        if (const auto* record = target->getAsRecordDecl()) {
            return types.pointer(structOf(*record).type, isMutable);
        }
        std::string ignored;
        const Type* element = map(target, ignored);
        // The address of something unknown is still an address.
        return types.pointer(element != nullptr ? element : types.voidType, isMutable);
    }

    /// Function pointers.
    const Type* mapFunction(const clang::FunctionType& function, std::string& problem) {
        const Type* result = map(function.getReturnType(), problem);
        std::vector<const Type*> parameters;
        // Without a name for a struct, Clang cannot help with a call.
        const auto isPassed = [](const Type* type) { return type != nullptr && (!isAggregate(type) || existsInC(type)); };
        bool isPlain = isPassed(result) && function.getCallConv() == clang::CC_C;
        if (const auto* full = llvm::dyn_cast<clang::FunctionProtoType>(&function)) {
            isPlain &= !full->isVariadic();
            for (const QualType parameter : full->getParamTypes()) {
                const Type* type = isPlain ? map(parameter, problem) : nullptr;
                isPlain &= isPassed(type);
                parameters.push_back(type);
            }
        }
        if (!isPlain) {
            problem = "function pointers with '...', unnamed structs or unknown types are not supported yet";
            return nullptr;
        }
        return types.function(result, parameters);
    }

    static bool isAggregate(const Type* type) { return type->is(TypeKind::Struct) || type->is(TypeKind::Array); }

    // ------------------------------------------------------------ structs

    StructInfo& structOf(const clang::RecordDecl& declaration) {
        const auto* record = llvm::cast<clang::RecordDecl>(declaration.getCanonicalDecl());
        StructInfo*& info = records[record];
        if (info != nullptr) {
            return *info;
        }
        info = &program.structs.emplace_back();
        const clang::TypedefNameDecl* alias = declaration.getTypedefNameForAnonDecl();
        info->name = declaration.getIdentifier() != nullptr ? view(declaration.getName())
                     : alias != nullptr                     ? view(alias->getName())
                     : declaration.isUnion()                ? "unnamed union"
                                                            : "unnamed struct";
        info->type = types.structure(info->name, info);
        info->module = current;
        info->isForeign = true;
        info->isUnion = declaration.isUnion();
        info->isPlaced = true;
        if (declaration.getIdentifier() != nullptr) {
            info->nameInC = std::string(declaration.isUnion() ? "union " : "struct ") + declaration.getName().str();
        } else if (alias != nullptr) {
            info->nameInC = alias->getName().str();
        }
        info->state = State::Done;
        info->defaults = State::Done;
        // Pointers in its fields may lead back here, so the entry comes first.
        StructInfo& result = *info;
        fill(result, *record);
        return result;
    }

    void fill(StructInfo& info, const clang::RecordDecl& declaration) {
        const clang::RecordDecl* record = declaration.getDefinition();
        if (record == nullptr || record->isInvalidDecl()) {
            info.isOpaque = true;
            return;
        }
        const clang::ASTRecordLayout& layout = ast().getASTRecordLayout(record);
        info.size = static_cast<uint64_t>(layout.getSize().getQuantity());
        info.alignment = static_cast<uint64_t>(layout.getAlignment().getQuantity());
        std::vector<Field> fields;
        addFields(info, *record, 0, false, fields);
        info.hasOwnLayout = !info.hidden.empty() || !isPlain(info, fields);
        info.fields = program.arena.copy(fields);
    }

    /// Adds the fields of a record, and of the unnamed ones in it.
    void addFields(StructInfo& info, const clang::RecordDecl& record, uint64_t start, bool isShared,
                   std::vector<Field>& fields) {
        const clang::ASTRecordLayout& layout = ast().getASTRecordLayout(&record);
        const auto members = std::ranges::distance(record.fields());
        isShared |= record.isUnion() && members > 1;
        for (const clang::FieldDecl* member : record.fields()) {
            const uint64_t bit = layout.getFieldOffset(member->getFieldIndex());
            const uint64_t offset = start + bit / 8;
            if (member->isAnonymousStructOrUnion()) {
                addFields(info, *member->getType()->getAsRecordDecl(), offset, isShared, fields);
                continue;
            }
            const std::string_view name = member->getIdentifier() != nullptr ? view(member->getName()) : "";
            std::string problem;
            const Type* type = nullptr;
            if (member->isUnnamedBitField()) {
                continue;
            }
            type = map(member->getType(), problem);
            if (type == nullptr) {
                info.hidden[name] = problem;
                info.hidesPointer = true;
                continue;
            }
            Field field{.name = name, .type = type, .isPublic = true};
            field.offset = offset;
            field.isShared = isShared;
            if (member->isBitField()) {
                field.bitCount = member->getBitWidthValue();
                field.firstBit = static_cast<unsigned>(bit % 8);
            }
            fields.push_back(field);
        }
    }

    /// Size and alignment, as this compiler lays types out.
    struct Layout {
        uint64_t size;
        uint64_t alignment;
    };
    static Layout layoutOf(const Type* type) {
        switch (type->kind) {
        case TypeKind::Bool: return {1, 1};
        case TypeKind::Integer:
        case TypeKind::Float:
        case TypeKind::Character: return {type->bits / 8u, type->bits / 8u};
        case TypeKind::Vector: {
            const uint64_t size = std::bit_ceil(layoutOf(type->element).size * type->length);
            return {size, size};
        }
        case TypeKind::Array: {
            const Layout element = layoutOf(type->element);
            return {element.size * type->length, element.alignment};
        }
        case TypeKind::Struct: return {type->structure->size, type->structure->alignment};
        default: return {8, 8};
        }
    }
    static bool isPlain(const StructInfo& info, const std::vector<Field>& fields) {
        const auto padded = [](uint64_t size, uint64_t alignment) {
            return (size + alignment - 1) / alignment * alignment;
        };
        Layout whole{0, 1};
        for (const Field& field : fields) {
            const Layout layout = layoutOf(field.type);
            if (field.isShared || field.bitCount != 0 || padded(whole.size, layout.alignment) != field.offset) {
                return false;
            }
            whole.size = field.offset + layout.size;
            whole.alignment = std::max(whole.alignment, layout.alignment);
        }
        return whole.alignment == info.alignment && padded(whole.size, whole.alignment) == info.size;
    }

    // ------------------------------------------------------------ names

    std::optional<CSymbol> find(const Module& header, std::string_view name, int depth) {
        const auto found = names.find(name);
        const Names known = found != names.end() ? found->second : Names{};
        clang::Preprocessor& preprocessor = compiler->getPreprocessor();
        const clang::MacroInfo* macro =
            preprocessor.getMacroInfo(preprocessor.getIdentifierInfo(llvm::StringRef(name)));
        if (macro != nullptr && !isReachable(header, macro->getDefinitionLoc()) &&
            !preprocessor.getSourceManager().isWrittenInBuiltinFile(macro->getDefinitionLoc())) {
            macro = nullptr;
        }
        if (macro != nullptr && !macro->isFunctionLike()) {
            const std::string_view other = soleName(*macro);
            // `#define stdout stdout` only tells that the name exists.
            if (other != name || known.ordinary == nullptr) {
                if (!other.empty() && depth < 20) {
                    if (std::optional<CSymbol> target = find(header, other, depth + 1)) {
                        return target;
                    }
                }
                return macroSymbol(known.probe, *macro);
            }
        }
        std::optional<CSymbol> result;
        if (isReachable(header, known.ordinary)) {
            result = symbolOf(*known.ordinary);
        }
        if (isReachable(header, known.tag) && (!result || result->type == nullptr)) {
            // `struct stat` and the function `stat` go by one name here.
            CSymbol tag = typeSymbol(ast().getCanonicalTagType(known.tag));
            if (!result || !result->problem.empty()) {
                result = std::move(tag);
            } else {
                result->type = tag.type;
            }
        }
        if (!result && macro != nullptr) {
            return CSymbol{.problem = "it is a macro with parameters, which only C can use"};
        }
        return result;
    }

    /// The name that a macro stands for, if it is nothing but a name.
    static std::string_view soleName(const clang::MacroInfo& macro) {
        if (macro.getNumTokens() != 1 || macro.getReplacementToken(0).getIdentifierInfo() == nullptr) {
            return {};
        }
        return view(macro.getReplacementToken(0).getIdentifierInfo()->getName());
    }

    CSymbol typeSymbol(QualType type) {
        CSymbol result;
        // A struct that is only declared is still good for pointers.
        const auto* record = type->getAsRecordDecl();
        result.type = record != nullptr ? structOf(*record).type : map(type, result.problem);
        return result;
    }

    const CSymbol& symbolOf(const clang::NamedDecl& declaration) {
        const auto [entry, isNew] = symbols.try_emplace(declaration.getCanonicalDecl());
        if (isNew) {
            CSymbol made = makeSymbol(declaration);
            symbols[declaration.getCanonicalDecl()] = std::move(made);
        }
        return symbols[declaration.getCanonicalDecl()];
    }

    CSymbol makeSymbol(const clang::NamedDecl& declaration) {
        std::string reason;
        if (declaration.getAvailability(&reason) == clang::AR_Unavailable) {
            return {.problem = reason.empty() ? "the header marks it as unavailable" : reason};
        }
        if (const auto* alias = llvm::dyn_cast<clang::TypedefNameDecl>(&declaration)) {
            return typeSymbol(ast().getTypedefType(clang::ElaboratedTypeKeyword::None, std::nullopt, alias));
        }
        if (const auto* item = llvm::dyn_cast<clang::EnumConstantDecl>(&declaration)) {
            const auto* list = llvm::cast<clang::EnumDecl>(item->getDeclContext());
            const bool isNamed = list->getIdentifier() != nullptr || list->getTypedefNameForAnonDecl() != nullptr;
            std::string ignored;
            return {.value = integer(item->getInitVal(), isNamed ? map(list->getIntegerType(), ignored) : nullptr)};
        }
        if (const auto* variable = llvm::dyn_cast<clang::VarDecl>(&declaration)) {
            return makeGlobal(*variable);
        }
        if (const auto* function = llvm::dyn_cast<clang::FunctionDecl>(&declaration)) {
            return makeFunction(*function);
        }
        return {.problem = "it is neither a type, a function, a variable nor a constant"};
    }

    CSymbol makeGlobal(const clang::VarDecl& variable) {
        CSymbol result;
        const Type* type = map(variable.getType(), result.problem);
        if (type == nullptr) {
            return result;
        }
        if (!variable.isExternallyVisible() || variable.getAnyInitializer() != nullptr) {
            const clang::Expr* value = variable.getAnyInitializer();
            if (value == nullptr || !variable.getType().isConstQualified()) {
                return {.problem = "every C file has its own copy of this variable"};
            }
            return constant(*value, "its value is not a constant that this compiler understands");
        }
        Global& global = program.globals.emplace_back();
        global.name = view(variable.getName());
        global.type = type;
        global.isMutable = !variable.getType().isConstQualified();
        global.module = current;
        global.state = State::Done;
        global.isExtern = true;
        global.isThreadLocal = variable.getTLSKind() != clang::VarDecl::TLS_None;
        global.linkName = linkName(variable);
        return {.global = &global};
    }

    static std::string linkName(const clang::NamedDecl& declaration) {
        // LLVM uses a name after this byte exactly as it is.
        const auto* label = declaration.getAttr<clang::AsmLabelAttr>();
        return label != nullptr ? "\1" + label->getLabel().str() : declaration.getName().str();
    }

    CSymbol makeFunction(const clang::FunctionDecl& function) {
        const llvm::StringRef name = function.getName();
        if (function.hasAttr<clang::ReturnsTwiceAttr>() || name == "setjmp" || name == "_setjmp" ||
            name == "sigsetjmp" || name == "vfork") {
            return {.problem = "it returns twice, which works only in C"};
        }
        if (name == "alloca") {
            return {.problem = "it reserves memory in the function that calls it, which works only in C"};
        }
        if (function.getType()->castAs<clang::FunctionType>()->getCallConv() != clang::CC_C) {
            return {.problem = "it has a calling convention that is not supported yet"};
        }
        std::string problem;
        const Type* result = function.isNoReturn() ? types.never : map(function.getReturnType(), problem);
        if (result == nullptr) {
            return {.problem = "its result cannot be used: " + problem};
        }
        // A struct without a name can only be passed where the header names it.
        const auto isUnnamed = [](const Type* type) { return isAggregate(type) && !existsInC(type); };
        bool needsBridge = isUnnamed(result) || function.isInlined() || !function.isExternallyVisible();
        bool hasPointer = holdsPointer(result);
        std::vector<Local*> parameters;
        std::vector<const Type*> parameterTypes;
        for (const clang::ParmVarDecl* parameter : function.parameters()) {
            const Type* type = map(parameter->getType(), problem);
            if (type == nullptr) {
                return {.problem = std::format("its parameter {} cannot be used: {}", parameters.size() + 1, problem)};
            }
            if (type->is(TypeKind::Optional) && isNonNull(function, *parameter)) {
                type = type->element;
            }
            needsBridge |= isUnnamed(type);
            hasPointer |= holdsPointer(type);
            Local* local = program.arena.create<Local>();
            local->name = view(parameter->getName());
            local->type = type;
            parameters.push_back(local);
            parameterTypes.push_back(type);
        }
        if (needsBridge && function.isVariadic()) {
            return {.problem = "it takes '...' and also needs help from C, which is not supported yet"};
        }
        Function& made = program.functions.emplace_back();
        made.name = view(name);
        made.module = current;
        made.isPublic = true;
        made.linkName = linkName(function);
        made.result = made.success = result;
        made.signature = made.check = State::Done;
        made.parameters = std::move(parameters);
        made.defaults.resize(parameterTypes.size());
        made.type = types.function(result, parameterTypes);
        made.isExtern = true;
        made.isVariadic = function.isVariadic();
        // The compiler cannot see what C does with a pointer.
        made.isUnsafe = hasPointer || made.isVariadic;
        if (needsBridge) {
            made.linkName = bridgePrefix + name.str();
            made.isBridge = true;
            bridged.push_back(&function);
        }
        return {.function = &made};
    }

    static bool isNonNull(const clang::FunctionDecl& function, const clang::ParmVarDecl& parameter) {
        if (parameter.hasAttr<clang::NonNullAttr>()) {
            return true;
        }
        const unsigned index = parameter.getFunctionScopeIndex();
        return std::ranges::any_of(function.specific_attrs<clang::NonNullAttr>(), [&](const auto* attribute) {
            return attribute->isNonNull(index);
        });
    }

    // ------------------------------------------------------------ constants

    Expr* make(ExprKind kind, const Type* type) {
        Expr* expr = program.arena.create<Expr>();
        expr->kind = kind;
        expr->type = type;
        return expr;
    }

    /// A number that fits itself to the code around it, like a literal.
    Expr* integer(const llvm::APSInt& value, const Type* natural) {
        Expr* expr = make(ExprKind::Integer, types.int32);
        expr->integer = &program.integers.emplace_back(value.extend(literalBits), false);
        expr->isUntyped = true;
        expr->natural = natural;
        return expr;
    }

    CSymbol macroSymbol(const clang::TypedefDecl* probe, const clang::MacroInfo& macro) {
        constexpr std::string_view noValue = "this macro has no constant value";
        if (macro.getNumTokens() == 0) {
            return {.problem = "this macro is empty"};
        }
        if (probe == nullptr || probe->isInvalidDecl()) {
            return {.problem = std::string(noValue)};
        }
        const QualType type = probe->getUnderlyingType();
        if (const auto* expression = llvm::dyn_cast<clang::TypeOfExprType>(type)) {
            return constant(*expression->getUnderlyingExpr(), noValue);
        }
        if (const auto* named = llvm::dyn_cast<clang::TypeOfType>(type)) {
            return typeSymbol(named->getUnmodifiedType());
        }
        return {.problem = std::string(noValue)};
    }

    CSymbol constant(const clang::Expr& expression, std::string_view otherwise) {
        const clang::Expr* inner = expression.IgnoreParenCasts();
        const QualType type = expression.getType();
        CSymbol result;
        if (const auto* literal = llvm::dyn_cast<clang::StringLiteral>(inner);
            literal != nullptr && literal->getCharByteWidth() == 1 && (type->isPointerType() || type->isArrayType())) {
            result.value = make(ExprKind::String, types.string);
            result.value->text = program.texts.emplace_back(literal->getBytes());
            return result;
        }
        clang::Expr::EvalResult evaluated;
        const bool isKnown = !expression.containsErrors() && !expression.isValueDependent() &&
                             !type->isArrayType() && expression.EvaluateAsRValue(evaluated, ast()) &&
                             !evaluated.HasSideEffects;
        const Type* natural = isKnown ? map(type, result.problem) : nullptr;
        if (natural == nullptr) {
            result.problem = result.problem.empty() ? otherwise : result.problem;
            return result;
        }
        const clang::APValue& value = evaluated.Val;
        if (value.isInt()) {
            result.value = integer(value.getInt(), natural);
            if (natural->is(TypeKind::Bool) || natural->is(TypeKind::Character)) {
                result.value->type = natural;
                result.value->isUntyped = false;
                result.value->natural = nullptr;
                result.value->integer = &program.integers.emplace_back(
                    value.getInt().extOrTrunc(natural->is(TypeKind::Bool) ? 1 : natural->bits), true);
            } else if (natural == types.int32) {
                result.value->natural = nullptr;
            }
        } else if (value.isFloat() && value.getFloat().isFinite()) {
            llvm::APFloat number = value.getFloat();
            bool isInexact = false;
            number.convert(llvm::APFloat::IEEEquad(), llvm::APFloat::rmNearestTiesToEven, &isInexact);
            result.value = make(ExprKind::Float, types.float64);
            result.value->real = &program.reals.emplace_back(number);
            result.value->isUntyped = true;
            result.value->natural = natural;
        } else if (value.isLValue() && value.getLValueBase().isNull() && natural->isNullable()) {
            const auto address = static_cast<uint64_t>(value.getLValueOffset().getQuantity());
            if (address == 0) {
                result.value = make(ExprKind::Null, types.optional(types.voidType));
            } else {
                // Such as MAP_FAILED, which is -1 as a pointer.
                Expr* number = make(ExprKind::Integer, types.usize);
                number->integer = &program.integers.emplace_back(llvm::APInt(64, address), true);
                result.value = make(ExprKind::Convert, natural);
                result.value->a = number;
                result.value->conversion = Conversion::Reinterpret;
            }
        } else {
            result.problem = otherwise;
        }
        return result;
    }

    // ------------------------------------------------------------ bridges

    /// A C function that calls another. Structs go through pointers, as this
    /// compiler passes them everywhere.
    std::string bridgeTo(const clang::FunctionDecl& function) {
        const clang::PrintingPolicy policy(ast().getLangOpts());
        const auto declare = [&](QualType type, std::string name) {
            type.getUnqualifiedType().getAsStringInternal(name, policy);
            return name;
        };
        const auto inMemory = [&](QualType type) {
            std::string ignored;
            return hasRulesInC(map(type, ignored));
        };
        const std::string name = function.getName().str();
        std::string parameters;
        std::string arguments;
        const QualType result = function.getReturnType();
        if (inMemory(result)) {
            parameters = declare(result, "*result");
        }
        for (size_t i = 0; i < function.getNumParams(); ++i) {
            const QualType type = function.getParamDecl(static_cast<unsigned>(i))->getType();
            const std::string place = std::format("a{}", i);
            parameters += (parameters.empty() ? "" : ", ") + declare(type, inMemory(type) ? "*" + place : place);
            arguments += (i == 0 ? "" : ", ") + (inMemory(type) ? "*" + place : place);
        }
        const std::string head = std::format("{}{}({})", bridgePrefix, name, parameters.empty() ? "void" : parameters);
        const std::string call = std::format("({})({});", name, arguments);
        // Intrinsics are only for processors with certain features.
        const auto* target = function.getAttr<clang::TargetAttr>();
        const std::string features = target == nullptr ? "" : std::format("__attribute__((target(\"{}\"))) ", std::string_view(target->getFeaturesStr()));
        return features + (inMemory(result) ? "void " + head : declare(result, head)) + " { " +
               (inMemory(result) ? "*result = " : result->isVoidType() ? "" : "return ") + call + " }\n";
    }
};

// ---------------------------------------------------------------- the parts that Clang calls

/// Keeps the first error of each header. Errors in the probes are expected.
struct Headers::Reader::Diagnostics : clang::DiagnosticConsumer {
    Reader& reader;
    explicit Diagnostics(Reader& reader) : reader(reader) {}

    void HandleDiagnostic(clang::DiagnosticsEngine::Level level, const clang::Diagnostic& diagnostic) override {
        if (level < clang::DiagnosticsEngine::Error) {
            return;
        }
        llvm::SmallString<128> message;
        diagnostic.FormatDiagnostic(message);
        if (!diagnostic.hasSourceManager() || diagnostic.getLocation().isInvalid()) {
            reader.problems.try_emplace(nullptr, message.str());
            return;
        }
        const clang::SourceManager& manager = diagnostic.getSourceManager();
        if (const auto line = reader.importOf(manager, diagnostic.getLocation())) {
            const clang::PresumedLoc place = manager.getPresumedLoc(diagnostic.getLocation());
            reader.problems.try_emplace(
                reader.roots[*line],
                std::format("{}:{}: {}", place.getFilename(), place.getLine(), message.c_str()));
        }
    }
};

/// Remembers which file includes which.
struct Headers::Reader::Includes : clang::PPCallbacks {
    Reader& reader;
    const clang::SourceManager& manager;
    Includes(Reader& reader, const clang::SourceManager& manager) : reader(reader), manager(manager) {}

    void InclusionDirective(clang::SourceLocation place, const clang::Token&, llvm::StringRef, bool,
                            clang::CharSourceRange, clang::OptionalFileEntryRef file, llvm::StringRef,
                            llvm::StringRef, const clang::Module*, bool, clang::SrcMgr::CharacteristicKind) override {
        if (!file) {
            return;
        }
        const clang::FileID from = manager.getFileID(manager.getExpansionLoc(place));
        if (from == manager.getMainFileID()) {
            if (const auto line = reader.importOf(manager, place)) {
                reader.files[reader.roots[*line]] = &file->getFileEntry();
            }
        } else if (const auto entry = manager.getFileEntryRefForID(from)) {
            reader.includes[&entry->getFileEntry()].insert(&file->getFileEntry());
        }
    }
};

/// Runs after all headers. Adds a typedef for each macro that the program may
/// use, because Clang works out what a macro is only where it is used.
struct Headers::Reader::Probe : clang::PragmaHandler {
    Reader& reader;
    explicit Probe(Reader& reader) : PragmaHandler(probePragma), reader(reader) {}

    void HandlePragma(clang::Preprocessor& preprocessor, clang::PragmaIntroducer, clang::Token& first) override {
        const clang::SourceLocation place = first.getLocation();
        preprocessor.DiscardUntilEndOfDirective();
        std::string text;
        for (const std::string& start : reader.wantedNames) {
            // A macro that is just a name leads to the next one.
            std::string name = start;
            for (int steps = 0; steps < 20 && !name.empty(); ++steps) {
                const clang::MacroInfo* macro = preprocessor.getMacroInfo(preprocessor.getIdentifierInfo(name));
                if (macro == nullptr || !isExpression(*macro)) {
                    break;
                }
                text += std::format("typedef __typeof__({}) {}{};\n", name, probePrefix, name);
                name = soleName(*macro);
            }
        }
        const clang::FileID file = preprocessor.getSourceManager().createFileID(
            llvm::MemoryBuffer::getMemBufferCopy(text, "<macros>"), clang::SrcMgr::C_User, 0, 0, place);
        preprocessor.EnterSourceFile(file, nullptr, place);
    }

    /// Whether the text of a macro could be a value or a type. It must not be
    /// able to change the meaning of what comes after it.
    static bool isExpression(const clang::MacroInfo& macro) {
        if (macro.isFunctionLike() || macro.getNumTokens() == 0) {
            return false;
        }
        std::string open;
        for (const clang::Token& token : macro.tokens()) {
            switch (token.getKind()) {
            case clang::tok::l_paren: open += ')'; break;
            case clang::tok::l_square: open += ']'; break;
            case clang::tok::l_brace: open += '}'; break;
            case clang::tok::r_paren:
            case clang::tok::r_square:
            case clang::tok::r_brace: {
                const char closing = token.is(clang::tok::r_paren) ? ')' : token.is(clang::tok::r_square) ? ']' : '}';
                if (open.empty() || open.back() != closing) {
                    return false;
                }
                open.pop_back();
                break;
            }
            case clang::tok::comma:
                if (open.empty()) {
                    return false;
                }
                break;
            case clang::tok::semi:
            case clang::tok::hash:
            case clang::tok::hashhash: return false;
            default: break;
            }
        }
        return open.empty();
    }
};

struct Headers::Reader::Action : clang::ASTFrontendAction {
    Reader& reader;
    explicit Action(Reader& reader) : reader(reader) {}

    std::unique_ptr<clang::ASTConsumer> CreateASTConsumer(clang::CompilerInstance& compiler,
                                                          llvm::StringRef) override {
        clang::Preprocessor& preprocessor = compiler.getPreprocessor();
        preprocessor.addPPCallbacks(std::make_unique<Includes>(reader, compiler.getSourceManager()));
        preprocessor.AddPragmaHandler(new Probe(reader)); // The preprocessor deletes it.
        return std::make_unique<clang::ASTConsumer>();
    }
};

/// The values between braces in a text are not tokens of the file. A name too
/// many does no harm, so this takes all that follow a dot.
void Headers::Reader::addNamesInText(std::string_view text) {
    const auto isPartOfName = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_'; };
    for (size_t dot = text.find('.'); dot != std::string_view::npos; dot = text.find('.', dot + 1)) {
        const std::string_view rest = text.substr(dot + 1);
        const auto length = static_cast<size_t>(std::ranges::find_if_not(rest, isPartOfName) - rest.begin());
        if (length > 0 && std::isdigit(static_cast<unsigned char>(rest[0])) == 0) {
            wantedNames.emplace(rest.substr(0, length));
        }
    }
}

void Headers::Reader::read(ModuleSet& set) {
    if (set.headers.empty()) {
        return;
    }
    for (Module& header : set.headers) {
        const std::string name =
            header.headerPath.empty() ? '<' + header.name + '>' : '"' + header.headerPath + '"';
        // All on one line, whose number tells which import it is.
        imports += "#include " + name + "\n";
        roots.push_back(&header);
    }
    for (const Module& module : set.modules) {
        const auto& tokens = module.tree.source.tokens;
        for (size_t i = 1; i < tokens.size(); ++i) {
            if (tokens[i - 1].kind == TokenKind::Dot) {
                wantedNames.emplace(module.file->text(tokens[i].range));
            }
        }
        for (const Token& token : tokens) {
            if (token.kind == TokenKind::String) {
                addNamesInText(module.file->text(token.range));
            }
        }
    }

    const auto readAll = [&](const std::string& text) {
        consumer = std::make_unique<Diagnostics>(*this);
        const auto system = createFileSystem(options, {{"imports.c", text + "#pragma " + probePragma + "\n"}});
        std::vector<std::string> command = clangCommand(options);
        command.insert(command.end(), {"-fsyntax-only", "-w", "-ferror-limit=0", "-fno-spell-checking",
                                       std::string(virtualFolder) + "/imports.c"});
        if (options.keepsComments) {
            command.insert(command.end() - 1, {"-fparse-all-comments", "-fretain-comments-from-system-headers"});
        }
        std::shared_ptr<clang::CompilerInvocation> invocation = createInvocation(command, system, *consumer);
        if (invocation == nullptr) {
            return false;
        }
        invocation->getFrontendOpts().SkipFunctionBodies = true;
        compiler = std::make_unique<clang::CompilerInstance>(std::move(invocation));
        compiler->setVirtualFileSystem(system);
        compiler->createDiagnostics(consumer.get(), false);
        if (!compiler->createTarget()) {
            return false;
        }
        // The action is never ended, because that would throw the result away.
        action = std::make_unique<Action>(*this);
        if (!action->BeginSourceFile(*compiler, compiler->getFrontendOpts().Inputs[0])) {
            return false;
        }
        llvm::consumeError(action->Execute());
        return true;
    };
    const auto report = [&](const Module* header, const std::string& message, const std::string& hint) {
        for (Module& module : set.modules) {
            for (const auto& [node, target] : module.imports) {
                if (const auto* import = as<HeaderImportDecl>(node); import != nullptr && (header == nullptr || target == header)) {
                    module.diagnostics.error(module.tree.source.tokens[import->header].range, message, hint);
                    if (header == nullptr) {
                        return;
                    }
                }
            }
        }
    };

    const bool isDone = readAll(imports);
    for (const auto& [header, problem] : problems) {
        if (header == nullptr) {
            report(nullptr, "Clang cannot read C headers: " + problem, "");
        } else if (files.contains(header)) {
            report(header, std::format("the C header '{}' has an error", header->name), problem);
        } else {
            report(header, std::format("there is no C header '{}'", header->name),
                   "name the folder it is in with 'includeFolders' in 'project.cru', or with '-I<folder>'");
        }
    }
    if (!isDone && problems.empty()) {
        report(nullptr, "Clang cannot read C headers", "");
    }
    // Clang stops at a missing header, so the ones after it are not known.
    isRead = isDone && problems.empty();
    if (isRead) {
        index();
    }
}

std::optional<CSymbol> Headers::Reader::find(const Module& header, std::string_view name) {
    if (!isRead) {
        return CSymbol{.type = types.error};
    }
    current = const_cast<Module*>(&header);
    return find(header, name, 0);
}

std::optional<Headers::Description> Headers::Reader::describe(const Module& header, std::string_view name) {
    if (!isRead) {
        return std::nullopt;
    }
    const clang::SourceManager& manager = ast().getSourceManager();
    const auto at = [&](clang::SourceLocation place) {
        const clang::PresumedLoc known = manager.getPresumedLoc(manager.getExpansionLoc(place));
        Description result;
        if (known.isValid()) {
            result.path = known.getFilename();
            result.place = {known.getLine(), known.getColumn()};
        }
        return result;
    };
    const auto found = names.find(name);
    const Names all = found != names.end() ? found->second : Names{};
    const clang::NamedDecl* declaration = isReachable(header, all.ordinary) ? all.ordinary : isReachable(header, all.tag) ? all.tag : nullptr;
    if (declaration == nullptr) {
        clang::Preprocessor& preprocessor = compiler->getPreprocessor();
        const clang::MacroInfo* macro = preprocessor.getMacroInfo(preprocessor.getIdentifierInfo(llvm::StringRef(name)));
        if (macro == nullptr) {
            return std::nullopt;
        }
        Description result = at(macro->getDefinitionLoc());
        result.declaration = std::format("#define {}", name);
        for (const clang::Token& token : macro->tokens()) {
            result.declaration += (token.hasLeadingSpace() || &token == macro->tokens().data() ? " " : "") + preprocessor.getSpelling(token);
        }
        return result;
    }
    Description result = at(declaration->getLocation());
    clang::PrintingPolicy policy(ast().getLangOpts());
    policy.TerseOutput = true;
    policy.AnonymousTagNameStyle = llvm::to_underlying(clang::PrintingPolicy::AnonymousTagMode::Plain);
    policy.SuppressDeclAttributes = true;
    policy.Bool = true; // `_Bool` is only what the headers make of it.
    const auto commentOf = [&](const clang::Decl* decl) {
        const clang::RawComment* comment = ast().getRawCommentForAnyRedecl(decl);
        return comment != nullptr ? comment->getFormattedText(manager, ast().getDiagnostics()) : std::string();
    };
    result.comment = commentOf(declaration);

    // What a name for a struct or an enum means is in the struct or enum.
    const auto* alias = llvm::dyn_cast<clang::TypedefNameDecl>(declaration);
    const clang::TagDecl* tag = alias != nullptr ? alias->getUnderlyingType()->getAsTagDecl() : llvm::dyn_cast<clang::TagDecl>(declaration);
    if (alias != nullptr && tag != nullptr && ast().getCanonicalType(alias->getUnderlyingType()) != ast().getCanonicalTagType(tag)) {
        tag = nullptr; // Such as a pointer to one.
    }
    const clang::TagDecl* definition = tag != nullptr ? tag->getDefinition() : nullptr;
    if (definition != nullptr) {
        if (alias == nullptr || definition->getName().empty() || definition->getName() == alias->getName()) {
            const Description place = at(definition->getLocation());
            result.path = place.path;
            result.place = place.place;
        } else {
            llvm::raw_string_ostream stream(result.declaration);
            alias->print(stream, policy);
            stream << ";\n";
        }
        if (result.comment.empty()) {
            result.comment = commentOf(definition);
        }
        const std::string known = alias != nullptr && definition->getName().empty() ? alias->getNameAsString() : definition->getNameAsString();
        result.declaration += insideOf(*definition, known, policy, commentOf);
    } else {
        llvm::raw_string_ostream stream(result.declaration);
        declaration->print(stream, policy);
        if (result.declaration.starts_with("extern ")) {
            result.declaration.erase(0, 7);
        }
    }

    if (const auto* type = llvm::dyn_cast<clang::TypeDecl>(declaration)) {
        result.isType = true;
        const QualType value = alias != nullptr ? alias->getUnderlyingType() : QualType(ast().getCanonicalTypeDeclType(type));
        if (!value->isIncompleteType() && !value->isFunctionType() && !declaration->isInvalidDecl()) {
            const clang::TypeInfo info = ast().getTypeInfo(value);
            result.size = info.Width / 8;
            result.alignment = info.Align / 8;
        }
        if (const auto* record = llvm::dyn_cast_or_null<clang::RecordDecl>(definition); record != nullptr && !record->isUnion() && result.size) {
            uint64_t used = 0;
            for (const clang::FieldDecl* field : record->fields()) {
                used += field->isBitField() ? *result.size * 8 : field->getType()->isIncompleteType() ? 0 : ast().getTypeSize(field->getType());
            }
            result.unused = used / 8 < *result.size ? *result.size - used / 8 : 0;
        }
    }
    return result;
}

std::string Headers::Reader::insideOf(const clang::TagDecl& definition, const std::string& name, const clang::PrintingPolicy& policy,
                                      const std::function<std::string(const clang::Decl*)>& commentOf) {
    constexpr size_t mostLines = 40;
    std::vector<std::pair<std::string, std::string>> lines; ///< Code, and what to say about it.
    size_t count = 0;
    // Only a short comment fits behind something.
    const auto about = [&](const clang::Decl* decl) {
        std::string text = commentOf(decl);
        std::ranges::replace(text, '\n', ' ');
        const size_t begin = std::min(text.find_first_not_of("< "), text.size());
        text = text.substr(begin, text.find_last_not_of(' ') + 1 - begin);
        return text.size() <= 90 ? text : "";
    };
    const auto add = [&](std::string code, std::string text) {
        if (++count <= mostLines) {
            lines.emplace_back(std::move(code), std::move(text));
        }
    };
    if (const auto* record = llvm::dyn_cast<clang::RecordDecl>(&definition)) {
        const bool isKnown = !record->isInvalidDecl();
        const clang::ASTRecordLayout* layout = isKnown ? &ast().getASTRecordLayout(record) : nullptr;
        for (const clang::FieldDecl* field : record->fields()) {
            std::string code = field->getNameAsString();
            field->getType().getAsStringInternal(code, policy);
            std::string text;
            if (layout != nullptr && !field->isBitField() && !field->getType()->isIncompleteType()) {
                text = bytesAt(static_cast<uint64_t>(ast().getTypeSizeInChars(field->getType()).getQuantity()), layout->getFieldOffset(field->getFieldIndex()) / 8);
            } else if (field->isBitField()) {
                code += std::format(" : {}", field->getBitWidthValue());
            }
            const std::string comment = about(field);
            add(code + ";", text + (text.empty() || comment.empty() ? "" : ". ") + comment);
        }
    } else if (const auto* list = llvm::dyn_cast<clang::EnumDecl>(&definition)) {
        for (const clang::EnumConstantDecl* item : list->enumerators()) {
            add(std::format("{} = {},", view(item->getName()), llvm::toString(item->getInitVal(), 10)), about(item));
        }
    }
    std::string result = std::format("{}{}{}", view(definition.getKindName()), name.empty() ? "" : " ", name);
    return result + "\n{\n" + linesWithComments(lines) + (count > mostLines ? std::format("    // and {} more\n", count - mostLines) : "") + "}";
}

std::vector<std::string> Headers::Reader::list(const Module& header) {
    std::vector<std::string> result;
    if (!isRead) {
        return result;
    }
    for (const auto& [name, all] : names) {
        if (isReachable(header, all.ordinary) || isReachable(header, all.tag)) {
            result.emplace_back(name);
        }
    }
    const clang::Preprocessor& preprocessor = compiler->getPreprocessor();
    for (const auto& [name, state] : preprocessor.macros()) {
        const clang::MacroInfo* macro = preprocessor.getMacroInfo(name);
        if (macro != nullptr && Probe::isExpression(*macro) && isReachable(header, macro->getDefinitionLoc())) {
            result.emplace_back(view(name->getName()));
        }
    }
    std::ranges::sort(result);
    const auto rest = std::ranges::unique(result);
    result.erase(rest.begin(), rest.end());
    return result;
}

std::unique_ptr<llvm::Module> Headers::Reader::makeBridges(llvm::LLVMContext& context, bool isOptimized,
                                                           const std::string& more, bool usesHeaders,
                                                           std::string& problem) {
    if (bridged.empty() && more.empty()) {
        return nullptr;
    }
    std::string text = bridged.empty() && !usesHeaders ? "" : imports;
    for (const clang::FunctionDecl* function : bridged) {
        text += bridgeTo(*function);
    }
    text += more;
    llvm::raw_string_ostream stream(problem);
    clang::DiagnosticOptions diagnosticOptions;
    clang::TextDiagnosticPrinter printer(stream, diagnosticOptions);
    const auto system = createFileSystem(options, {{"bridges.c", text}});
    std::vector<std::string> command = clangCommand(options);
    command.insert(command.end(), {"-w", isOptimized ? "-O2" : "-O0", "-Xclang", "-disable-llvm-passes",
                                   std::string(virtualFolder) + "/bridges.c"});
    std::shared_ptr<clang::CompilerInvocation> invocation = createInvocation(command, system, printer);
    if (invocation == nullptr) {
        return nullptr;
    }
    clang::CompilerInstance bridgeCompiler(std::move(invocation));
    bridgeCompiler.setVirtualFileSystem(system);
    bridgeCompiler.createDiagnostics(&printer, false);
    clang::EmitLLVMOnlyAction emit(&context);
    if (!bridgeCompiler.ExecuteAction(emit)) {
        problem = "a call to C did not work\n" + problem;
        return nullptr;
    }
    return emit.takeModule();
}

Headers::Headers(const COptions& options, Program& program)
    : reader(std::make_unique<Reader>(options, program)) {}
Headers::~Headers() = default;

void Headers::read(ModuleSet& set) { reader->read(set); }

std::optional<CSymbol> Headers::find(const Module& header, std::string_view name) { return reader->find(header, name); }

std::optional<Headers::Description> Headers::describe(const Module& header, std::string_view name) { return reader->describe(header, name); }

std::vector<std::string> Headers::list(const Module& header) { return reader->list(header); }

std::unique_ptr<llvm::Module> Headers::makeBridges(llvm::LLVMContext& context, bool isOptimized,
                                                   const std::string& text, bool usesHeaders, std::string& problem) {
    return reader->makeBridges(context, isOptimized, text, usesHeaders, problem);
}

} // namespace crucio
