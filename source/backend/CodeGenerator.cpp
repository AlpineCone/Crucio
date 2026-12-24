#include "backend/CodeGenerator.h"

#include "backend/DebugMap.h"
#include "c/Calls.h"
#include "semantic/Module.h"

#include <llvm/Analysis/CGSCCPassManager.h>
#include <llvm/ADT/StringSet.h>
#include <llvm/Analysis/LoopAnalysisManager.h>
#include <llvm/BinaryFormat/Dwarf.h>
#include <llvm/IR/DIBuilder.h>
#include <llvm/IR/DiagnosticInfo.h>
#include <llvm/IR/DiagnosticPrinter.h>
#include <llvm/IR/InlineAsm.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/LegacyPassManager.h>
#include <llvm/IR/MDBuilder.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Linker/Linker.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Transforms/Instrumentation/ThreadSanitizer.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/Path.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/TargetParser/Host.h>
#include <llvm/Transforms/Utils/BasicBlockUtils.h>
#include <llvm/Transforms/Utils/ModuleUtils.h>

#include <algorithm>
#include <format>
#include <optional>
#include <unordered_map>

namespace crucio {

namespace {

using llvm::APFloat;
using llvm::APInt;
using llvm::BasicBlock;
using llvm::Value;

/// Structs, arrays, enums with data, and optionals and results of them live in
/// memory, and code passes their address around. All other types are LLVM values.
bool isAggregate(const Type* type) {
    while (type->is(TypeKind::Optional) || type->is(TypeKind::Result)) {
        if (type->is(TypeKind::Result) && type->failure->enumeration->hasPayload) {
            return true;
        }
        type = type->element;
    }
    return type->is(TypeKind::Struct) || type->is(TypeKind::Array) ||
           (type->is(TypeKind::Enum) && type->enumeration->hasPayload);
}

/// The integer type that holds an enum without data; other types as they are.
const Type* withoutEnum(const Type* type) {
    return type->is(TypeKind::Enum) && !type->enumeration->hasPayload ? type->enumeration->tag : type;
}

/// The metadata that lists where each piece of inline assembly stands.
constexpr const char* assemblyPlaces = "crucio.assembly";

bool hasValue(const Type* type) { return !type->is(TypeKind::Void) && !type->is(TypeKind::Never); }

class Generator {
public:
    Generator(const Program& program, llvm::LLVMContext& context, llvm::TargetMachine& target, const TargetOptions& options)
        : program(program), context(context), mode(options.mode), kind(options.kind), hasDebugInfo(options.hasDebugInfo || options.mode == BuildMode::Debug), runsTests(options.runsTests), debugMap(options.debugMap),
          module(std::make_unique<llvm::Module>(program.file->path(), context)), builder(context),
          layout(target.createDataLayout()), debug(*module), calls([this](const Type* type) { return sizeOf(type); }) {
        module->setDataLayout(layout);
        module->setTargetTriple(target.getTargetTriple());
        if (!hasNoSystem(target.getTargetTriple())) {
            module->setPICLevel(llvm::PICLevel::BigPIC);
        }
        if (!hasNoSystem(target.getTargetTriple()) && !target.getTargetTriple().isAndroid() && kind == OutputKind::Executable) {
            // Other code may become part of a shared library.
            module->setPIELevel(llvm::PIELevel::Large);
        }
        pointerType = builder.getPtrTy();
        sizeType = builder.getInt64Ty();
        sliceType = llvm::StructType::get(context, {pointerType, sizeType});
    }

    /// The functions that Clang has to make.
    const CallWriter& neededCalls() const { return calls; }

    /// Gives the functions from Clang the properties of what they stand for.
    void finishCalls(llvm::Module& whole) {
        for (const std::string& name : bodies) {
            whole.getFunction(name)->setLinkage(llvm::GlobalValue::InternalLinkage);
        }
        for (const Function* function : exports) {
            llvm::Function* made = whole.getFunction(functionsForC.at(function));
            // Code from headers may know the function as well.
            if (llvm::Function* known = whole.getFunction(function->linkName)) {
                known->replaceAllUsesWith(made);
                known->eraseFromParent();
            }
            made->setName(function->linkName);
            made->setLinkage(llvm::GlobalValue::ExternalLinkage);
            giveOut(*made, *function);
        }
    }

    TypeLayouts::Layout layoutOf(const Type* type) { return {sizeOf(type), alignment(type).value()}; }

    uint64_t fieldOffset(const Type* type, unsigned index) {
        return type->structure->hasOwnLayout ? type->structure->fields[index].offset
                                             : layout.getStructLayout(llvm::cast<llvm::StructType>(lower(type)))->getElementOffset(index).getFixedValue();
    }

    uint64_t partOffset(const Type* type, unsigned index) {
        return layout.getStructLayout(llvm::cast<llvm::StructType>(lower(type)))->getElementOffset(index).getFixedValue();
    }

    uint64_t payloadOffset(const Type* type, const Variant& variant, unsigned item) {
        return partOffset(type, 1) + layout.getStructLayout(payloadType(variant))->getElementOffset(item).getFixedValue();
    }

    std::unique_ptr<llvm::Module> run() {
        startDebugInfo();
        // Functions with a body first, so declarations of the same C name in
        // other modules refer to them.
        for (const bool hasBody : {true, false}) {
            for (const Function& function : program.functions) {
                const bool isUnused = function.declaration != nullptr && function.declaration->body != nullptr && function.body == nullptr;
                const bool buildsType = function.success != nullptr && function.success->is(TypeKind::Type);
                const bool isReal = !function.isTemplate && !function.isAbstract && !isUnused && !buildsType && (runsTests || !function.isTest);
                if (isReal && !function.module->isLibrary && (function.body != nullptr) == hasBody) {
                    codeOf(function);
                    if (function.isExported && needsClang(function.type)) {
                        codeForC(function);
                    }
                }
            }
        }
        for (const Global& global : program.globals) {
            if (!global.isExtern && (global.module == nullptr || !global.module->isLibrary)) {
                defineGlobal(global);
            }
        }
        if (runsTests && !program.tests.empty()) {
            codeOf(*program.startTest);
            codeOf(*program.endTest);
        }
        // This finds the functions of the library that the program needs.
        for (size_t i = 0; i < pendingFunctions.size(); ++i) {
            define(*pendingFunctions[i]);
        }
        // Comparing one type can need the comparison of another.
        while (!pendingComparisons.empty()) {
            const auto [type, compare] = pendingComparisons.back();
            pendingComparisons.pop_back();
            defineComparison(type, compare);
        }
        if (runsTests) {
            defineStart();
        } else if (program.main != nullptr && (kind == OutputKind::Executable || kind == OutputKind::Object)) {
            defineStart();
        }
        if (!placed.empty()) {
            // The linker script may be the only one that knows them.
            llvm::appendToUsed(*module, placed);
        }
        debug.finalize();
        return std::move(module);
    }

private:
    const Program& program;
    llvm::LLVMContext& context;
    BuildMode mode;
    OutputKind kind;
    bool hasDebugInfo;
    bool runsTests;
    DebugMap* debugMap; ///< Set if the program is made for a debugger.
    std::unique_ptr<llvm::Module> module;
    llvm::IRBuilder<> builder;
    llvm::DataLayout layout;
    llvm::DIBuilder debug;
    CallWriter calls;
    std::map<std::pair<const Type*, std::vector<const Type*>>, std::string> callsToC;
    std::unordered_map<const Function*, std::string> functionsForC;
    std::vector<const Function*> exports; ///< The ones among those whose names C knows.
    std::vector<std::string> bodies;      ///< What those call.
    std::vector<llvm::GlobalValue*> placed; ///< What has a section of its own.

    llvm::PointerType* pointerType = nullptr;
    llvm::IntegerType* sizeType = nullptr;
    llvm::StructType* sliceType = nullptr;
    std::unordered_map<const Type*, llvm::Type*> lowered;
    std::unordered_map<const Function*, llvm::Function*> functions;
    std::vector<const Function*> pendingFunctions; ///< The ones whose bodies the program needs.
    std::unordered_map<const Global*, llvm::GlobalVariable*> globals;
    /// Places in packed structs from C.
    std::unordered_map<const Value*, llvm::Align> lessAligned;
    std::unordered_map<const MethodTable*, llvm::GlobalVariable*> tables;
    std::unordered_map<const Type*, llvm::Function*> comparisons;
    std::vector<std::pair<const Type*, llvm::Function*>> pendingComparisons;
    std::map<std::string, llvm::GlobalVariable*, std::less<>> strings;
    std::map<const Type*, std::unique_ptr<Type>> capturingTypes;
    std::map<const Type*, llvm::Function*> forwarders;
    llvm::Function* trapFunction = nullptr;
    llvm::GlobalVariable* siteFlags = nullptr; ///< A byte for each place where a debugger can stop.
    llvm::AllocaInst* frame = nullptr;         ///< What a debugger knows about the call of this function.
    uint32_t frameSlots = 0;
    uint32_t lastVariable = DebugMap::none; ///< The latest one that can be seen at this place.
    std::map<const SourceFile*, llvm::DIFile*> debugFiles;
    std::unordered_map<const Type*, llvm::DIType*> debugTypes;
    llvm::DICompileUnit* debugUnit = nullptr;
    llvm::DILocalScope* debugScope = nullptr; ///< The function or block that is being made.

    // The function being generated.
    const Function* current = nullptr;
    llvm::Function* code = nullptr;
    llvm::Instruction* allocations = nullptr; ///< New stack slots go before this.
    Value* resultSlot = nullptr;              ///< Where an aggregate result goes.
    std::unordered_map<const Local*, Value*> locals;
    std::vector<std::vector<const Stmt*>> scopes; ///< The defers of each open block.
    struct Loop {
        BasicBlock* next;
        BasicBlock* end;
        size_t scopeCount;
    };
    std::unordered_map<const Stmt*, Loop> loops;

    bool isChecked() const { return mode != BuildMode::ReleaseFast; }

    // ------------------------------------------------------------ types

    llvm::Type* lower(const Type* type) {
        llvm::Type*& result = lowered[type];
        if (result == nullptr) {
            // Lowering an element may move the entry, so it is looked up again.
            llvm::Type* made = makeType(type);
            return lowered[type] = made;
        }
        return result;
    }

    llvm::Type* makeType(const Type* type) {
        switch (type->kind) {
        case TypeKind::Error:
        case TypeKind::Void:
        case TypeKind::Never: return builder.getVoidTy();
        case TypeKind::Bool: return builder.getInt1Ty();
        case TypeKind::Integer:
        case TypeKind::Character: return builder.getIntNTy(type->bits);
        case TypeKind::Float: return llvm::Type::getFloatingPointTy(context, semantics(type));
        case TypeKind::Pointer:
        case TypeKind::Function: return pointerType;
        case TypeKind::Capturing: // The code, and what it gets behind its other arguments.
        case TypeKind::InterfacePointer: return llvm::StructType::get(context, {pointerType, pointerType});
        case TypeKind::Interface:
        case TypeKind::Type:
        case TypeKind::Parameter: return nullptr;
        case TypeKind::Slice: return sliceType;
        case TypeKind::Array: return llvm::ArrayType::get(lower(type->element), type->length);
        case TypeKind::Vector:
            // Each bool is a byte, so that it has an address.
            return llvm::FixedVectorType::get(type->element->is(TypeKind::Bool) ? builder.getInt8Ty() : lower(type->element),
                                              static_cast<unsigned>(type->length));
        case TypeKind::Optional:
            return type->isNullable()
                       ? static_cast<llvm::Type*>(pointerType)
                       : llvm::StructType::get(context, {lower(type->element), builder.getInt1Ty()});
        case TypeKind::Enum: return makeEnumType(*type->enumeration);
        case TypeKind::Result:
            return llvm::StructType::get(context, {hasValue(type->element) ? lower(type->element)
                                                                          : llvm::StructType::get(context),
                                                   lower(type->failure), builder.getInt1Ty()});
        case TypeKind::Struct: {
            if (const StructInfo& info = *type->structure; info.hasOwnLayout) {
                return llvm::StructType::create(context, {room(info.size, info.alignment)},
                                                std::string(type->name));
            }
            std::vector<llvm::Type*> fields;
            for (const Field& field : type->structure->fields) {
                fields.push_back(lower(field.type));
            }
            return llvm::StructType::create(context, fields, std::string(type->name));
        }
        }
        return nullptr;
    }

    /// An enum with data is the tag, and then room for the data of any variant.
    llvm::Type* makeEnumType(const EnumInfo& info) {
        llvm::Type* tag = lower(info.tag);
        if (!info.hasPayload) {
            return tag;
        }
        uint64_t align = layout.getABITypeAlign(tag).value();
        uint64_t bytes = 0;
        for (const Variant& variant : info.variants) {
            llvm::Type* data = payloadType(variant);
            align = std::max(align, layout.getABITypeAlign(data).value());
            bytes = std::max<uint64_t>(bytes, layout.getTypeAllocSize(data));
        }
        return llvm::StructType::get(context, {tag, room(bytes, align)});
    }

    /// Memory for at least this many bytes. Units as large as the alignment give
    /// the whole that alignment, and only vectors can have more than 16 bytes.
    llvm::Type* room(uint64_t bytes, uint64_t align) {
        llvm::Type* unit = align > 16 ? static_cast<llvm::Type*>(llvm::FixedVectorType::get(builder.getInt8Ty(), static_cast<unsigned>(align)))
                                      : builder.getIntNTy(static_cast<unsigned>(align * 8));
        return llvm::ArrayType::get(unit, (bytes + align - 1) / align);
    }

    llvm::StructType* payloadType(const Variant& variant) {
        std::vector<llvm::Type*> fields;
        for (const Type* type : variant.payload) {
            fields.push_back(lower(type));
        }
        return llvm::StructType::get(context, fields);
    }

    /// The address of one part of the data of an enum value.
    Value* payloadPart(const Type* type, Value* base, const Variant& variant, unsigned index) {
        return builder.CreateStructGEP(payloadType(variant), member(type, base, 1), index);
    }

    llvm::ConstantInt* tagOf(const Variant& variant) { return llvm::ConstantInt::get(context, *variant.value); }

    /// The number that tells the variants apart, of an enum value or the
    /// address of one with data.
    Value* loadTag(const Type* type, Value* value) {
        const EnumInfo& info = *type->enumeration;
        return info.hasPayload ? builder.CreateLoad(lower(info.tag), value) : value;
    }

    static const llvm::fltSemantics& semantics(const Type* type) {
        switch (type->bits) {
        case 16: return APFloat::IEEEhalf();
        case 32: return APFloat::IEEEsingle();
        case 64: return APFloat::IEEEdouble();
        default: return APFloat::IEEEquad();
        }
    }

    llvm::Align alignment(const Type* type) { return layout.getABITypeAlign(lower(type)); }
    uint64_t sizeOf(const Type* type) { return layout.getTypeAllocSize(lower(type)); }

    llvm::ConstantInt* size(uint64_t value) { return llvm::ConstantInt::get(sizeType, value); }

    // ------------------------------------------------------------ functions

    // Functions pass an aggregate as a pointer to a copy, and return one through
    // a pointer in front of the other arguments. C has other rules, which depend
    // on the system. A function as a value can come from C or go there, so it
    // always follows those of C if C knows all of its types. When they differ
    // from the ones here, Clang makes the function that stands between.

    llvm::FunctionType* signature(const Type* type, bool isVariadic) {
        std::vector<llvm::Type*> parameters;
        const bool viaMemory = isAggregate(type->element);
        if (viaMemory) {
            parameters.push_back(pointerType);
        }
        for (const Type* parameter : type->parameters) {
            parameters.push_back(isAggregate(parameter) ? pointerType : lower(parameter));
        }
        if (type->is(TypeKind::Capturing)) {
            parameters.push_back(pointerType);
        }
        return llvm::FunctionType::get(viaMemory ? builder.getVoidTy() : lower(type->element), parameters,
                                       isVariadic);
    }

    /// Whether C leaves it to the caller to widen a small number to an int. On
    /// the other systems nothing is known about the bits above it.
    std::optional<llvm::Attribute::AttrKind> extension(const Type* type) const {
        type = withoutEnum(type);
        const llvm::Triple& triple = module->getTargetTriple();
        if ((triple.isAArch64() && !triple.isOSDarwin()) || (triple.isOSWindows() && !type->is(TypeKind::Bool))) {
            return std::nullopt;
        }
        if (type->is(TypeKind::Bool) ||
            ((type->is(TypeKind::Integer) || type->is(TypeKind::Character)) && type->bits < 32)) {
            return type->isSigned ? llvm::Attribute::SExt : llvm::Attribute::ZExt;
        }
        return std::nullopt;
    }

    /// The type of a function with captured variables. It needs no entry in the
    /// table of types, because only its parts matter here.
    const Type* capturing(const Type* function) {
        std::unique_ptr<Type>& type = capturingTypes[function];
        if (type == nullptr) {
            type = std::make_unique<Type>(*function);
            type->kind = TypeKind::Capturing;
        }
        return type.get();
    }

    /// The code that calls an ordinary function, whose address it gets, where a
    /// capturing one is wanted.
    llvm::Function* forwarder(const Type* type) {
        llvm::Function*& known = forwarders[type];
        if (known == nullptr) {
            known = llvm::Function::Create(signature(capturing(type), false), llvm::GlobalValue::InternalLinkage,
                                           "crucio.forward", *module);
            known->setAttributes(attributes(type));
            prepare(*known);
            llvm::IRBuilder<> body(BasicBlock::Create(context, "entry", known));
            std::vector<Value*> arguments;
            for (llvm::Argument& argument : known->args()) {
                arguments.push_back(&argument);
            }
            Value* target = arguments.back();
            arguments.pop_back();
            if (needsClang(type)) {
                const auto slot = [&](const Type* wanted) { return body.CreateAlloca(lower(wanted)); };
                Value* result = callC(body, type, {}, false, target, arguments, slot);
                finishBody(body, type, result);
                return known;
            }
            llvm::CallInst* result = body.CreateCall(signature(type, false), target, arguments);
            result->setAttributes(attributes(type));
            result->setTailCall();
            finishBody(body, type, result);
        }
        return known;
    }

    static void finishBody(llvm::IRBuilder<>& body, const Type* type, Value* result) {
        if (type->element->is(TypeKind::Never)) {
            body.CreateUnreachable();
        } else if (result == nullptr || result->getType()->isVoidTy()) {
            body.CreateRetVoid();
        } else {
            body.CreateRet(result);
        }
    }

    /// How functions between this code and Clang look. They get the addresses of
    /// everything that C has rules for.
    llvm::FunctionType* signatureForClang(const Type* type, std::span<const Type* const> more, bool hasTarget) {
        std::vector<llvm::Type*> parameters;
        if (hasTarget) {
            parameters.push_back(pointerType);
        }
        const bool viaMemory = hasRulesInC(type->element);
        if (viaMemory) {
            parameters.push_back(pointerType);
        }
        for (const std::span<const Type* const> list : {type->parameters, more}) {
            for (const Type* parameter : list) {
                parameters.push_back(hasRulesInC(parameter) ? pointerType : lower(parameter));
            }
        }
        return llvm::FunctionType::get(viaMemory ? builder.getVoidTy() : lower(type->element), parameters, false);
    }

    llvm::AttributeList attributesForClang(const Type* type, std::span<const Type* const> more, bool hasTarget) {
        llvm::AttributeList list;
        unsigned index = (hasTarget ? 1 : 0) + (hasRulesInC(type->element) ? 1 : 0);
        if (const auto widening = extension(type->element)) {
            list = list.addRetAttribute(context, *widening);
        }
        for (const std::span<const Type* const> types : {type->parameters, more}) {
            for (const Type* parameter : types) {
                if (const auto widening = extension(parameter)) {
                    list = list.addParamAttribute(context, index, *widening);
                }
                ++index;
            }
        }
        return list;
    }

    /// Calls `target`, which follows the rules of C, or a function that Clang
    /// made, which needs no help. The arguments are as for functions here, with
    /// the ones of the types `more` at the end. `slot` gives memory.
    template <typename Slot>
    Value* callC(llvm::IRBuilder<>& at, const Type* type, const std::vector<const Type*>& more, bool isVariadic,
                 Value* target, const std::vector<Value*>& arguments, const Slot& slot, bool isBridge = false) {
        std::vector<Value*> passed;
        llvm::FunctionCallee callee(signatureForClang(type, more, !isBridge), target);
        if (!isBridge) {
            std::string& name = callsToC[{type, more}];
            if (name.empty()) {
                name = std::format("{}{}", bridgePrefix, callsToC.size());
                calls.addCall(name, type, more, isVariadic);
            }
            callee = module->getOrInsertFunction(name, callee.getFunctionType());
            passed.push_back(target);
        }
        const Type* resultType = type->element;
        Value* memory = nullptr;
        size_t next = 0;
        if (hasRulesInC(resultType)) {
            memory = isAggregate(resultType) ? arguments[next++] : slot(resultType);
            passed.push_back(memory);
        }
        for (const std::span<const Type* const> list : {type->parameters, std::span<const Type* const>(more)}) {
            for (const Type* parameter : list) {
                Value* argument = arguments[next++];
                if (hasRulesInC(parameter) && !isAggregate(parameter)) {
                    Value* place = slot(parameter);
                    at.CreateAlignedStore(argument, place, alignment(parameter));
                    argument = place;
                }
                passed.push_back(argument);
            }
        }
        llvm::CallInst* result = at.CreateCall(callee, passed);
        result->setAttributes(attributesForClang(type, more, !isBridge));
        if (memory == nullptr) {
            return hasValue(resultType) ? result : nullptr;
        }
        return isAggregate(resultType) ? nullptr : at.CreateAlignedLoad(lower(resultType), memory, alignment(resultType));
    }

    /// The address of a function for code that follows the rules of C.
    llvm::Function* codeForC(const Function& function) {
        const Type* type = function.type;
        if (!needsClang(type) || (function.isExtern && !function.isBridge)) {
            return codeOf(function);
        }
        std::string& name = functionsForC[&function];
        if (name.empty()) {
            const size_t number = functionsForC.size();
            name = std::format("{}function{}", bridgePrefix, number);
            if (function.isExported) {
                exports.push_back(&function);
            }
            // Between the two, for the types that go there as addresses.
            const std::string body = std::format("crucioBody_{}", number);
            llvm::Function* made = llvm::Function::Create(signatureForClang(type, {}, false), llvm::GlobalValue::ExternalLinkage, body, *module);
            made->setAttributes(attributesForClang(type, {}, false));
            prepare(*made);
            bodies.push_back(body);
            calls.addFunction(name, type, body);
            llvm::IRBuilder<> inner(BasicBlock::Create(context, "entry", made));
            std::vector<Value*> arguments;
            unsigned next = 0;
            Value* result = hasRulesInC(type->element) ? made->getArg(next++) : nullptr;
            if (result != nullptr && isAggregate(type->element)) {
                arguments.push_back(result);
            }
            for (const Type* parameter : type->parameters) {
                Value* argument = made->getArg(next++);
                arguments.push_back(hasRulesInC(parameter) && !isAggregate(parameter)
                                        ? inner.CreateAlignedLoad(lower(parameter), argument, alignment(parameter))
                                        : argument);
            }
            Value* value = nullptr;
            if (function.isBridge) {
                const auto slot = [&](const Type* wanted) { return inner.CreateAlloca(lower(wanted)); };
                value = callC(inner, type, {}, false, codeOf(function), arguments, slot, true);
            } else {
                llvm::CallInst* call = inner.CreateCall(codeOf(function), arguments);
                call->setAttributes(attributes(type));
                value = call->getType()->isVoidTy() ? nullptr : call;
            }
            if (value != nullptr && result != nullptr) {
                inner.CreateAlignedStore(value, result, alignment(type->element));
                value = nullptr;
            }
            finishBody(inner, type, value);
        }
        if (llvm::Function* known = module->getFunction(functionsForC[&function])) {
            return known;
        }
        return llvm::Function::Create(llvm::FunctionType::get(builder.getVoidTy(), false), llvm::GlobalValue::ExternalLinkage,
                                      functionsForC[&function], *module);
    }

    llvm::AttributeList attributes(const Type* type) {
        llvm::AttributeList list;
        unsigned first = 0;
        if (isAggregate(type->element)) {
            list = list.addParamAttribute(context, 0, llvm::Attribute::NoAlias);
            first = 1;
        } else if (const auto widening = extension(type->element)) {
            list = list.addRetAttribute(context, *widening);
        }
        for (size_t i = 0; i < type->parameters.size(); ++i) {
            if (const auto widening = extension(type->parameters[i])) {
                list = list.addParamAttribute(context, first + static_cast<unsigned>(i), *widening);
            }
        }
        if (type->element->is(TypeKind::Never)) {
            list = list.addFnAttribute(context, llvm::Attribute::NoReturn);
        }
        return list;
    }

    /// A function as code can use it. Its body is made later.
    llvm::Function* codeOf(const Function& function) {
        llvm::Function*& known = functions[&function];
        if (known == nullptr) {
            known = declare(function);
            if (function.body != nullptr) {
                pendingFunctions.push_back(&function);
            }
        }
        return known;
    }

    llvm::Function* declare(const Function& function) {
        const bool isHelped = needsClang(function.type) || function.isBridge;
        const bool isVisible = function.isExtern || (function.isExported && !isHelped);
        if (function.isExtern) {
            if (llvm::Function* known = module->getFunction(function.linkName)) {
                return known;
            }
        }
        if (function.isExtern && isHelped) {
            // Only functions from Clang call it, or it is one of them.
            return llvm::Function::Create(function.isBridge ? signatureForClang(function.type, {}, false)
                                                            : llvm::FunctionType::get(builder.getVoidTy(), false),
                                          llvm::GlobalValue::ExternalLinkage, function.linkName, *module);
        }
        llvm::Function* result = llvm::Function::Create(
            signature(function.captures.empty() ? function.type : capturing(function.type), function.isVariadic),
            isVisible ? llvm::GlobalValue::ExternalLinkage : llvm::GlobalValue::InternalLinkage,
            isHelped && function.isExported ? function.linkName + ".body" : function.linkName, *module);
        result->setAttributes(attributes(function.type));
        if (function.isExported && !isHelped) {
            giveOut(*result, function);
        }
        if (function.body != nullptr) {
            prepare(*result);
            if (!function.section.empty()) {
                result->setSection(function.section);
                placed.push_back(result);
            }
            if (function.isNaked) {
                result->removeFnAttr("frame-pointer");
                result->removeFnAttr("probe-stack");
                result->addFnAttr(llvm::Attribute::Naked);
                result->addFnAttr(llvm::Attribute::NoInline);
            }
        }
        return result;
    }

    /// Decides who can see a function that C can call.
    void giveOut(llvm::Function& made, const Function& function) const {
        if (kind == OutputKind::StaticLibrary || kind == OutputKind::SharedLibrary) {
            if (!function.isPublic) {
                made.setVisibility(llvm::GlobalValue::HiddenVisibility);
            } else if (kind == OutputKind::SharedLibrary && made.getParent()->getTargetTriple().isOSWindows()) {
                made.setDLLStorageClass(llvm::GlobalValue::DLLExportStorageClass);
            }
        }
    }

    /// Constants can hold the addresses of other globals, which are made first.
    /// The checker reports values that depend on themselves.
    llvm::GlobalVariable* defineGlobal(const Global& global) {
        if (const auto known = globals.find(&global); known != globals.end()) {
            return known->second;
        }
        if (global.isExtern) {
            llvm::GlobalVariable* outside = module->getNamedGlobal(global.linkName);
            if (outside == nullptr) {
                outside = new llvm::GlobalVariable(*module, lower(global.type), !global.isMutable,
                                                   llvm::GlobalValue::ExternalLinkage, nullptr, global.linkName);
                outside->setAlignment(alignment(global.type));
                outside->setThreadLocal(global.isThreadLocal);
            }
            return globals[&global] = outside;
        }
        llvm::Constant* value = constant(global.value);
        auto* made = new llvm::GlobalVariable(*module, value->getType(), !global.isMutable,
                                              llvm::GlobalValue::InternalLinkage, value,
                                              "crucio." + std::string(global.name));
        made->setAlignment(alignment(global.type));
        if (global.isExported) {
            if (llvm::GlobalVariable* known = module->getNamedGlobal(global.linkName)) {
                known->replaceAllUsesWith(made);
                known->eraseFromParent();
            }
            made->setName(global.linkName);
            made->setLinkage(llvm::GlobalValue::ExternalLinkage);
            if (!global.isPublic) {
                made->setVisibility(llvm::GlobalValue::HiddenVisibility);
            } else if (kind == OutputKind::SharedLibrary && module->getTargetTriple().isOSWindows()) {
                made->setDLLStorageClass(llvm::GlobalValue::DLLExportStorageClass);
            }
        }
        if (hasDebugInfo && global.declaration != nullptr) {
            const SourceFile* file = global.module->file.get();
            made->addDebugInfo(debug.createGlobalVariableExpression(debugUnit, llvm::StringRef(global.name), "", debugFileOf(file),
                                                                    file->lineColumn(global.module->tree.source.tokens[global.declaration->name.token].range.begin).line,
                                                                    debugType(global.type), !global.isExported));
        }
        if (!global.section.empty()) {
            made->setSection(global.section);
            placed.push_back(made);
        }
        return globals[&global] = made;
    }

    /// The address of a global or of a part of it.
    llvm::Constant* constantAddress(const Expr* place) {
        if (place->kind == ExprKind::Global) {
            return defineGlobal(*place->global);
        }
        const Type* type = place->a->type;
        uint64_t offset = 0;
        if (place->kind == ExprKind::Element) {
            offset = place->b->integer->getZExtValue() * sizeOf(type->element);
        } else if (type->structure->hasOwnLayout) {
            offset = type->structure->fields[place->index].offset;
        } else {
            offset = layout.getStructLayout(llvm::cast<llvm::StructType>(lower(type)))
                         ->getElementOffset(static_cast<unsigned>(place->index));
        }
        return llvm::ConstantExpr::getInBoundsGetElementPtr(builder.getInt8Ty(), constantAddress(place->a), size(offset));
    }

    llvm::GlobalVariable* defineTable(const MethodTable& table) {
        if (const auto known = tables.find(&table); known != tables.end()) {
            return known->second;
        }
        std::vector<llvm::Constant*> methods;
        for (const Function* method : table.methods) {
            methods.push_back(method != nullptr ? static_cast<llvm::Constant*>(codeOf(*method))
                                                : llvm::ConstantPointerNull::get(pointerType));
        }
        llvm::Constant* value = llvm::ConstantArray::get(llvm::ArrayType::get(pointerType, methods.size()), methods);
        llvm::GlobalVariable* global = new llvm::GlobalVariable(*module, value->getType(), true,
                                                                llvm::GlobalValue::InternalLinkage, value, table.name);
        global->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
        return tables[&table] = global;
    }

    /// Attributes of every function whose code is made here.
    void prepare(llvm::Function& function) {
        function.addFnAttr(llvm::Attribute::NoUnwind);
        const llvm::Triple& triple = module->getTargetTriple();
        if (hasNoSystem(triple)) {
            // An interrupt uses the stack right below what the function uses.
            function.addFnAttr(llvm::Attribute::NoRedZone);
        } else if (!triple.isOSWindows() && (triple.isX86() || triple.isAArch64())) {
            // Touches every page of a large frame, so running out of stack always
            // stops the program instead of writing to other memory.
            function.addFnAttr("probe-stack", "inline-asm");
        }
        if (mode == BuildMode::Debug) {
            function.addFnAttr("frame-pointer", "all");
        }
        if (mode != BuildMode::ReleaseFast) {
            function.setUWTableKind(llvm::UWTableKind::Async);
        }
    }

    void define(const Function& function) {
        begin(*functions[&function]);
        current = &function;
        startDebugScope(function);
        setLocation(function.body->range);
        startFrame(function);
        if (function.isNaked) {
            statement(function.body);
            builder.CreateUnreachable();
            finish();
            return;
        }
        auto argument = code->arg_begin();
        if (isAggregate(function.result)) {
            resultSlot = &*argument++;
        }
        unsigned number = 0;
        for (const Local* parameter : function.parameters) {
            Value* value = &*argument++;
            value->setName(llvm::StringRef(parameter->name));
            if (!isAggregate(parameter->type)) {
                Value* slot = allocate(parameter->type, parameter->name);
                store(value, slot, parameter->type);
                value = slot;
            }
            showVariable(parameter, value, ++number);
        }
        for (unsigned i = 0; i < function.captures.size(); ++i) {
            Value* place = builder.CreateConstInBoundsGEP1_64(pointerType, argument, i);
            llvm::LoadInst* captured = builder.CreateLoad(pointerType, place, llvm::StringRef(function.captures[i]->name));
            captured->setMetadata(llvm::LLVMContext::MD_nonnull, llvm::MDNode::get(context, {}));
            showVariable(function.captures[i], captured);
        }
        const std::string library = function.module != nullptr && function.module->isLibrary ? function.module->name : "";
        if ((library == "std.atomics" && defineAtomic(function)) || (library == "std.vectors" && defineVector(function))) {
            finish();
            return;
        }
        statement(function.body);
        if (function.success->is(TypeKind::Void)) {
            // The brace at the end, where people see what became of everything.
            visit({function.body->range.end - 1, function.body->range.end});
            succeed(nullptr);
        } else {
            builder.CreateUnreachable();
        }
        finish();
    }

    /// The functions of `std.atomics` that are an instruction. Returns false for
    /// all others.
    bool defineAtomic(const Function& function) {
        const std::string_view name = function.declaration->name.text;
        const bool isLoad = name == "loadWithOrder";
        const bool isStore = name == "storeWithOrder";
        const bool isExchange = name == "exchangeWithOrder";
        const bool isAdd = name == "addWithOrder";
        const bool isComparing = name == "exchangeExpected";
        if (!isLoad && !isStore && !isExchange && !isAdd && !isComparing) {
            return false;
        }
        using enum llvm::AtomicOrdering;
        const int64_t number = isComparing ? 2 : function.arguments[1].value->integer->getExtValue();
        const llvm::AtomicOrdering order = number == 0   ? Monotonic
                                           : number == 2 ? SequentiallyConsistent
                                           : isLoad      ? Acquire
                                           : isStore     ? Release
                                                         : AcquireRelease;
        const Type* const type = function.arguments[0].type;
        llvm::Type* const whole = lower(type);
        // These instructions work on whole bytes.
        llvm::Type* const unit = whole->isIntegerTy(1) ? builder.getInt8Ty() : whole;
        const llvm::Align alignment = layout.getABITypeAlign(unit);
        const auto given = [&](size_t i) {
            const Local* const parameter = function.parameters[i];
            Value* const value = load(parameter->type, locals[parameter]);
            return i > 0 && unit != whole ? builder.CreateZExt(value, unit) : value;
        };
        Value* result = nullptr;
        if (isLoad) {
            llvm::LoadInst* const read = builder.CreateAlignedLoad(unit, given(0), alignment);
            read->setAtomic(order);
            result = read;
        } else if (isStore) {
            builder.CreateAlignedStore(given(1), given(0), alignment)->setAtomic(order);
            builder.CreateRetVoid();
            return true;
        } else if (isComparing) {
            result = builder.CreateExtractValue(
                builder.CreateAtomicCmpXchg(given(0), given(1), given(2), alignment, order, order), 0);
        } else {
            result = builder.CreateAtomicRMW(isAdd ? llvm::AtomicRMWInst::Add : llvm::AtomicRMWInst::Xchg, given(0), given(1),
                                             alignment, order);
        }
        builder.CreateRet(unit != whole ? builder.CreateTrunc(result, whole) : result);
        return true;
    }

    /// The functions of `std.vectors` that LLVM does not turn into instructions
    /// for vectors by itself. They do the same as their code. Returns false for
    /// all others.
    bool defineVector(const Function& function) {
        const std::string_view name = function.declaration->name.text;
        const auto given = [&](size_t i) {
            const Local* const parameter = function.parameters[i];
            return load(parameter->type, locals[parameter]);
        };
        if (name == "chooseElements") {
            Value* const conditions = builder.CreateIsNotNull(given(0));
            builder.CreateRet(builder.CreateSelect(conditions, given(1), given(2)));
            return true;
        }
        if (name == "isAnyTrue") {
            builder.CreateRet(builder.CreateOrReduce(builder.CreateIsNotNull(given(0))));
            return true;
        }
        if (name != "areEqual" && name != "areLess" && name != "areLessOrEqual") {
            return false;
        }
        const Type* const type = function.parameters[0]->type->element;
        Value* const first = given(0);
        Value* const second = given(1);
        Value* const result = name == "areEqual"  ? equal(type, first, second)
                              : name == "areLess" ? order(BinaryOperator::Less, type, first, second)
                                                  : order(BinaryOperator::LessEqual, type, first, second);
        builder.CreateRet(builder.CreateZExt(result, lower(function.result)));
        return true;
    }

    void begin(llvm::Function& function) {
        code = &function;
        current = nullptr;
        resultSlot = nullptr;
        debugScope = nullptr;
        frame = nullptr;
        lastVariable = DebugMap::none;
        locals.clear();
        lessAligned.clear();
        loops.clear();
        scopes.clear();
        builder.SetInsertPoint(BasicBlock::Create(context, "entry", code));
        builder.SetCurrentDebugLocation(llvm::DebugLoc());
        // A marker that is removed at the end.
        allocations = builder.CreateAlloca(builder.getInt1Ty());
    }

    void finish() {
        finishFrame();
        allocations->eraseFromParent();
        llvm::EliminateUnreachableBlocks(*code);
    }

    /// The function that the C start-up code calls.
    void defineStart() {
        llvm::Function* start = llvm::Function::Create(
            llvm::FunctionType::get(builder.getInt32Ty(), {builder.getInt32Ty(), builder.getPtrTy()}, false),
            llvm::GlobalValue::ExternalLinkage, "main", *module);
        prepare(*start);
        begin(*start);
        for (const auto& [global, place] : globals) {
            if (global->module == nullptr || !global->module->isLibrary || global->module->name != "std.operatingSystem") {
                continue;
            }
            if (global->name == "argumentCount") {
                builder.CreateStore(start->getArg(0), place);
            } else if (global->name == "argumentPointers") {
                builder.CreateStore(start->getArg(1), place);
            }
        }
        startDebugger();
        if (runsTests) {
            runTests();
            finish();
            return;
        }
        llvm::Function* main = functions[program.main];
        Value* result = program.main->isFallible ? nullptr : builder.CreateCall(main);
        const Type* type = program.main->result;
        if (type->is(TypeKind::Result)) {
            startFallible(type, main);
        } else if (type->is(TypeKind::Never)) {
            builder.CreateUnreachable();
        } else {
            builder.CreateRet(type->is(TypeKind::Void) ? builder.getInt32(0) : result);
        }
        finish();
    }

    /// Runs all tests, and tells the library about each of them.
    void runTests() {
        const auto slice = [&](std::string_view value) {
            return llvm::ConstantStruct::get(sliceType, {llvm::cast<llvm::Constant>(text(value)), builder.getInt64(value.size())});
        };
        uint64_t number = 0;
        for (const Function* test : program.tests) {
            llvm::Constant* name = slice(test->name);
            BasicBlock* chosen = block("chosen");
            BasicBlock* next = block("next");
            builder.CreateCondBr(builder.CreateCall(functions[program.startTest], {builder.getInt64(number++), name}), chosen, next);
            builder.SetInsertPoint(chosen);
            const Type* type = test->result;
            llvm::AllocaInst* error = builder.CreateAlloca(sliceType);
            builder.CreateStore(slice(""), error);
            Value* result = nullptr;
            if (isAggregate(type)) {
                result = allocate(type);
                builder.CreateCall(functions[test], {result});
            } else {
                result = builder.CreateCall(functions[test]);
            }
            BasicBlock* ended = block("ended");
            if (type->is(TypeKind::Result)) {
                BasicBlock* failed = block("failed");
                builder.CreateCondBr(hasFailed(type, result), failed, ended);
                builder.SetInsertPoint(failed);
                forEachError(type, result, [&](const std::string& each) { builder.CreateStore(slice(each), error); });
            }
            builder.CreateBr(ended);
            builder.SetInsertPoint(ended);
            builder.CreateCall(functions[program.endTest], {name, builder.CreateLoad(sliceType, error)});
            builder.CreateBr(next);
            builder.SetInsertPoint(next);
        }
        builder.CreateRet(builder.getInt32(0));
    }

    /// Makes code that runs only for the error that a result has.
    void forEachError(const Type* type, Value* result, const std::function<void(const std::string&)>& make) {
        const Type* failure = type->failure;
        Value* tag = loadTag(failure, errorOf(type, result));
        for (const Variant& variant : failure->enumeration->variants) {
            BasicBlock* match = block("match");
            BasicBlock* next = block("next");
            builder.CreateCondBr(builder.CreateICmpEQ(tag, tagOf(variant)), match, next);
            builder.SetInsertPoint(match);
            make(std::format("{}.{}", variant.origin->name, variant.name));
            builder.CreateBr(next);
            builder.SetInsertPoint(next);
        }
    }

    /// Runs a main function that returns `!void`, and prints its error.
    void startFallible(const Type* type, llvm::Function* main) {
        Value* result = nullptr;
        if (isAggregate(type)) {
            result = allocate(type);
            builder.CreateCall(main, {result});
        } else {
            result = builder.CreateCall(main);
        }
        BasicBlock* failed = block("failed");
        BasicBlock* ended = block("ended");
        builder.CreateCondBr(hasFailed(type, result), failed, ended);
        builder.SetInsertPoint(failed);
        forEachError(type, result, [&](const std::string& each) { print(std::format("error: {}\n", each)); });
        builder.CreateRet(builder.getInt32(1));
        builder.SetInsertPoint(ended);
        builder.CreateRet(builder.getInt32(0));
    }

    /// Writes a text to the error output.
    void print(std::string_view message) {
        const bool isWindows = module->getTargetTriple().isOSWindows();
        llvm::Type* countType = isWindows ? builder.getInt32Ty() : builder.getInt64Ty();
        builder.CreateCall(writeFunction(), {builder.getInt32(2), text(message),
                                             llvm::ConstantInt::get(countType, message.size())});
    }

    llvm::FunctionCallee writeFunction() {
        const bool isWindows = module->getTargetTriple().isOSWindows();
        llvm::Type* countType = isWindows ? builder.getInt32Ty() : builder.getInt64Ty();
        return module->getOrInsertFunction(
            isWindows ? "_write" : "write",
            llvm::FunctionType::get(countType, {builder.getInt32Ty(), pointerType, countType}, false));
    }

    // ------------------------------------------------------------ debug information

    void startDebugInfo() {
        if (!hasDebugInfo) {
            return;
        }
        debugUnit = debug.createCompileUnit(llvm::DISourceLanguageName(llvm::dwarf::DW_LANG_C11), debugFileOf(program.file), "crucio",
                                            mode != BuildMode::Debug, "", 0);
        module->addModuleFlag(llvm::Module::Warning, "Debug Info Version", llvm::DEBUG_METADATA_VERSION);
        if (module->getTargetTriple().isWindowsMSVCEnvironment()) {
            module->addModuleFlag(llvm::Module::Warning, "CodeView", 1);
        } else {
            module->addModuleFlag(llvm::Module::Warning, "Dwarf Version", 5);
        }
    }

    llvm::DIFile* debugFileOf(const SourceFile* file) {
        llvm::DIFile*& result = debugFiles[file];
        if (result == nullptr) {
            llvm::SmallString<256> path(file->path());
            llvm::sys::fs::make_absolute(path);
            result = debug.createFile(llvm::sys::path::filename(path), llvm::sys::path::parent_path(path));
        }
        return result;
    }

    void startDebugScope(const Function& function) {
        if (!hasDebugInfo) {
            return;
        }
        llvm::DIFile* debugFile = debugFileOf(function.file);
        const unsigned line = function.file->lineColumn(function.body->range.begin).line;
        const std::string name = function.owner != nullptr
                                     ? std::format("{}.{}", function.owner->name, function.name)
                                     : std::string(function.name);
        auto flags = llvm::DISubprogram::SPFlagDefinition;
        if (mode != BuildMode::Debug) {
            flags |= llvm::DISubprogram::SPFlagOptimized;
        }
        llvm::DISubprogram* made = debug.createFunction(debugFile, name, function.linkName, debugFile, line, debugSignature(function.type), line,
                                                        llvm::DINode::FlagPrototyped, flags);
        debugScope = made;
        code->setSubprogram(made);
    }

    llvm::DISubroutineType* debugSignature(const Type* type) {
        std::vector<llvm::Metadata*> parts = {debugType(type->element)};
        for (const Type* parameter : type->parameters) {
            parts.push_back(debugType(parameter));
        }
        return debug.createSubroutineType(debug.getOrCreateTypeArray(parts));
    }

    /// How a debugger shows a type. Null for void.
    llvm::DIType* debugType(const Type* type) {
        if (const auto known = debugTypes.find(type); known != debugTypes.end()) {
            return known->second;
        }
        const std::string name = toString(type);
        const auto basic = [&](unsigned encoding) { return debug.createBasicType(name, sizeOf(type) * 8, encoding); };
        llvm::DIType* result = nullptr;
        switch (type->kind) {
        case TypeKind::Bool: result = basic(llvm::dwarf::DW_ATE_boolean); break;
        case TypeKind::Integer: result = basic(type->isSigned ? llvm::dwarf::DW_ATE_signed : llvm::dwarf::DW_ATE_unsigned); break;
        case TypeKind::Float: result = basic(llvm::dwarf::DW_ATE_float); break;
        case TypeKind::Character: result = basic(type->bits == 8 ? llvm::dwarf::DW_ATE_unsigned_char : llvm::dwarf::DW_ATE_UTF); break;
        case TypeKind::Pointer:
            // What it points to may lead back here.
            if (type->element->is(TypeKind::Struct) || type->element->is(TypeKind::Enum)) {
                debugType(type->element);
            }
            result = debug.createPointerType(debugType(type->element), 64);
            break;
        case TypeKind::Function: result = debug.createPointerType(debugSignature(type), 64); break;
        case TypeKind::Array:
        case TypeKind::Vector: {
            const llvm::DINodeArray range = debug.getOrCreateArray({debug.getOrCreateSubrange(0, static_cast<int64_t>(type->length))});
            const auto bits = static_cast<uint32_t>(alignment(type).value() * 8);
            result = type->is(TypeKind::Array) ? debug.createArrayType(sizeOf(type) * 8, bits, debugType(type->element), range)
                                               : debug.createVectorType(sizeOf(type) * 8, bits, debugType(type->element), range);
            break;
        }
        case TypeKind::Enum:
            if (!type->enumeration->hasPayload) {
                result = debugTag(type);
                break;
            }
            return debugStruct(type, name);
        case TypeKind::Optional:
            if (type->isNullable()) {
                result = debugType(type->element);
                break;
            }
            return debugStruct(type, name);
        case TypeKind::Slice:
        case TypeKind::Capturing:
        case TypeKind::InterfacePointer:
        case TypeKind::Result:
        case TypeKind::Struct: return debugStruct(type, name);
        default: break;
        }
        return debugTypes[type] = result;
    }

    /// The names of an enum without its data.
    llvm::DIType* debugTag(const Type* type) {
        std::vector<llvm::Metadata*> names;
        for (const Variant& variant : type->enumeration->variants) {
            names.push_back(debug.createEnumerator(variant.name, llvm::APSInt(*variant.value, !type->enumeration->tag->isSigned)));
        }
        const uint64_t bits = sizeOf(type->enumeration->tag) * 8;
        return debug.createEnumerationType(debugUnit, toString(type), nullptr, 0, bits, static_cast<uint32_t>(bits),
                                           debug.getOrCreateArray(names), debugType(type->enumeration->tag));
    }

    /// The types with several parts.
    llvm::DIType* debugStruct(const Type* type, const std::string& name) {
        llvm::Type* made = lower(type);
        const auto bits = static_cast<uint32_t>(alignment(type).value() * 8);
        const bool isUnion = type->is(TypeKind::Struct) && type->structure->isUnion;
        llvm::DICompositeType* whole =
            isUnion ? debug.createUnionType(debugUnit, name, nullptr, 0, sizeOf(type) * 8, bits, llvm::DINode::FlagZero, {})
                    : debug.createStructType(debugUnit, name, nullptr, 0, sizeOf(type) * 8, bits, llvm::DINode::FlagZero, nullptr, {});
        debugTypes[type] = whole; // The parts may lead back here.
        std::vector<llvm::Metadata*> parts;
        const auto add = [&](std::string_view part, llvm::DIType* partType, uint64_t bytes, uint64_t offset) {
            parts.push_back(debug.createMemberType(whole, llvm::StringRef(part), nullptr, 0, bytes * 8, 0, offset * 8, llvm::DINode::FlagZero, partType));
        };
        const auto offsetOf = [&](unsigned index) {
            return layout.getStructLayout(llvm::cast<llvm::StructType>(made))->getElementOffset(index).getFixedValue();
        };
        llvm::DIType* const address = debug.createPointerType(nullptr, 64);
        switch (type->kind) {
        case TypeKind::Slice:
            add("pointer", debug.createPointerType(debugType(type->element), 64), 8, 0);
            add("length", debugType(program.types.usize), 8, 8);
            break;
        case TypeKind::Capturing:
            add("function", address, 8, 0);
            add("variables", address, 8, 8);
            break;
        case TypeKind::InterfacePointer:
            add("value", address, 8, 0);
            add("methods", address, 8, 8);
            break;
        case TypeKind::Optional:
            add("value", debugType(type->element), sizeOf(type->element), 0);
            add("isPresent", debugType(program.types.boolean), 1, offsetOf(1));
            break;
        case TypeKind::Result:
            if (hasValue(type->element)) {
                add("value", debugType(type->element), sizeOf(type->element), 0);
            }
            add("error", debugType(type->failure), sizeOf(type->failure), offsetOf(1));
            add("hasFailed", debugType(program.types.boolean), 1, offsetOf(2));
            break;
        case TypeKind::Enum: {
            // The debugger sees the data of all variants next to each other.
            add("variant", debugTag(type), sizeOf(type->enumeration->tag), 0);
            for (const Variant& variant : type->enumeration->variants) {
                if (variant.payload.empty()) {
                    continue;
                }
                llvm::StructType* data = payloadType(variant);
                const llvm::StructLayout* places = layout.getStructLayout(data);
                std::vector<llvm::Metadata*> items;
                llvm::DICompositeType* group =
                    debug.createStructType(debugUnit, std::format("{}.{}", name, variant.name), nullptr, 0, layout.getTypeAllocSize(data) * 8,
                                           static_cast<uint32_t>(layout.getABITypeAlign(data).value() * 8), llvm::DINode::FlagZero, nullptr, {});
                for (unsigned i = 0; i < variant.payload.size(); ++i) {
                    const Type* item = variant.payload[i];
                    items.push_back(debug.createMemberType(group, std::format("value{}", i), nullptr, 0, sizeOf(item) * 8, 0,
                                                           places->getElementOffset(i).getFixedValue() * 8, llvm::DINode::FlagZero, debugType(item)));
                }
                debug.replaceArrays(group, debug.getOrCreateArray(items));
                add(variant.name, group, layout.getTypeAllocSize(data), offsetOf(1));
            }
            break;
        }
        default:
            for (unsigned i = 0; i < type->structure->fields.size(); ++i) {
                const Field& field = type->structure->fields[i];
                const uint64_t offset = type->structure->hasOwnLayout ? field.offset : offsetOf(i);
                if (field.bitCount != 0) {
                    parts.push_back(debug.createBitFieldMemberType(whole, llvm::StringRef(field.name), nullptr, 0, field.bitCount,
                                                                   offset * 8 + field.firstBit, offset * 8, llvm::DINode::FlagZero, debugType(field.type)));
                } else {
                    add(field.name, debugType(field.type), sizeOf(field.type), offset);
                }
            }
            break;
        }
        debug.replaceArrays(whole, debug.getOrCreateArray(parts));
        return debugTypes[type] = whole;
    }

    // ------------------------------------------------------------ the debugger of the IDE

    llvm::FunctionCallee debuggerFunction(const char* name, llvm::ArrayRef<llvm::Type*> parameters) {
        return module->getOrInsertFunction(name, llvm::FunctionType::get(builder.getVoidTy(), parameters, false));
    }

    static constexpr uint64_t frameHead = 24; ///< The size of `Frame` in `runtime/debugger.c`.

    /// Only the code of the program itself is watched, and not the standard library.
    void startFrame(const Function& function) {
        if (debugMap == nullptr || function.isNaked || function.module == nullptr || function.module->isLibrary) {
            return;
        }
        llvm::IRBuilder<> entry(allocations);
        frame = entry.CreateAlloca(builder.getInt8Ty());
        frame->setAlignment(llvm::Align(8));
        frameSlots = 0;
        builder.CreateStore(builder.getInt32(static_cast<uint32_t>(debugMap->functions.size())), inFrame(8));
        builder.CreateStore(builder.getInt32(static_cast<uint32_t>(debugMap->sites.size())), inFrame(12));
        builder.CreateCall(debuggerFunction("__crucio_debug_enter", {pointerType}), {frame});
        std::string name(function.name);
        if (function.owner != nullptr) {
            name = std::format("{}.{}", function.owner->name, function.name);
        }
        debugMap->functions.push_back({name, function.file, function.module});
        visit(function.body->range, false);
    }

    void finishFrame() {
        if (frame == nullptr) {
            return;
        }
        frame->setAllocatedType(llvm::ArrayType::get(builder.getInt8Ty(), frameHead + uint64_t{8} * frameSlots));
        for (BasicBlock& block : *code) {
            if (auto* result = llvm::dyn_cast_or_null<llvm::ReturnInst>(block.getTerminator())) {
                llvm::CallInst::Create(debuggerFunction("__crucio_debug_leave", {pointerType}), {frame}, "", result->getIterator());
            }
        }
        frame = nullptr;
    }

    Value* inFrame(uint64_t offset) { return builder.CreateConstInBoundsGEP1_64(builder.getInt8Ty(), frame, offset); }

    /// A place where the program can stop. Without a debugger, this makes no code.
    void visit(SourceRange range, bool canStop = true) {
        if (frame == nullptr) {
            return;
        }
        const auto number = static_cast<uint32_t>(debugMap->sites.size());
        debugMap->sites.push_back({current->file->lineColumn(range.begin), static_cast<uint32_t>(debugMap->functions.size() - 1), lastVariable, canStop});
        if (!canStop) {
            return;
        }
        if (siteFlags == nullptr) {
            // How many there are is known at the end.
            siteFlags = new llvm::GlobalVariable(*module, builder.getInt8Ty(), false, llvm::GlobalValue::ExternalLinkage, nullptr, "crucio.siteFlags");
        }
        setLocation(range);
        builder.CreateStore(builder.getInt32(number), inFrame(12));
        llvm::LoadInst* flags = builder.CreateLoad(builder.getInt8Ty(), builder.CreateConstInBoundsGEP1_64(builder.getInt8Ty(), siteFlags, number));
        flags->setAtomic(llvm::AtomicOrdering::Monotonic);
        BasicBlock* reached = block("reached");
        BasicBlock* next = block("next");
        builder.CreateCondBr(builder.CreateIsNotNull(flags), reached, next, llvm::MDBuilder(context).createUnlikelyBranchWeights());
        builder.SetInsertPoint(reached);
        builder.CreateCall(debuggerFunction("__crucio_debug_reached", {builder.getInt32Ty()}), {builder.getInt32(number)});
        builder.CreateBr(next);
        builder.SetInsertPoint(next);
    }

    /// Lets the debugger find a variable from here on.
    void rememberVariable(const Local* local, Value* place) {
        if (frame == nullptr || local->name.empty() || local->name == "_") {
            return;
        }
        builder.CreateStore(place, inFrame(frameHead + uint64_t{8} * frameSlots));
        debugMap->variables.push_back({std::string(local->name), local->type, frameSlots, lastVariable});
        lastVariable = static_cast<uint32_t>(debugMap->variables.size() - 1);
        ++frameSlots;
    }

    /// Connects the program with the debugger before it does anything else.
    void startDebugger() {
        if (debugMap == nullptr) {
            return;
        }
        std::vector<llvm::Constant*> lines;
        for (const DebugMap::Site& site : debugMap->sites) {
            lines.push_back(builder.getInt32(site.place.line));
        }
        std::vector<llvm::Constant*> places;
        for (const Global& global : program.globals) {
            const auto known = globals.find(&global);
            if (known != globals.end() && global.declaration != nullptr && global.module != nullptr && !global.module->isLibrary && !global.isExtern && !global.isThreadLocal) {
                debugMap->globals.push_back(&global);
                places.push_back(known->second);
            }
        }
        const auto table = [&](llvm::ArrayType* type, llvm::Constant* value, bool isConstant, const char* name) {
            return new llvm::GlobalVariable(*module, type, isConstant, llvm::GlobalValue::InternalLinkage, value, name);
        };
        llvm::ArrayType* flagsType = llvm::ArrayType::get(builder.getInt8Ty(), lines.size());
        llvm::GlobalVariable* flags = table(flagsType, llvm::ConstantAggregateZero::get(flagsType), false, "crucio.flags");
        if (siteFlags != nullptr) {
            siteFlags->replaceAllUsesWith(flags);
            siteFlags->eraseFromParent();
            siteFlags = nullptr;
        }
        llvm::ArrayType* linesType = llvm::ArrayType::get(builder.getInt32Ty(), lines.size());
        llvm::ArrayType* placesType = llvm::ArrayType::get(pointerType, places.size());
        builder.CreateCall(debuggerFunction("__crucio_debug_start", {pointerType, pointerType, builder.getInt32Ty(), pointerType, builder.getInt32Ty()}),
                           {flags, table(linesType, llvm::ConstantArray::get(linesType, lines), true, "crucio.lines"),
                            builder.getInt32(static_cast<uint32_t>(lines.size())),
                            table(placesType, llvm::ConstantArray::get(placesType, places), true, "crucio.places"),
                            builder.getInt32(static_cast<uint32_t>(places.size()))});
    }

    /// Tells the debugger where a variable is. `number` counts the parameters
    /// from 1.
    void showVariable(const Local* local, Value* place, unsigned number = 0) {
        locals[local] = place;
        rememberVariable(local, place);
        if (debugScope == nullptr || local->name.empty() || local->name == "_") {
            return;
        }
        llvm::DIFile* debugFile = debugFileOf(current->file);
        const LineColumn where = current->file->lineColumn(local->range.begin);
        llvm::DIType* type = debugType(local->type);
        llvm::DILocalVariable* variable =
            number != 0 ? debug.createParameterVariable(debugScope, llvm::StringRef(local->name), number, debugFile, where.line, type, true)
                        : debug.createAutoVariable(debugScope, llvm::StringRef(local->name), debugFile, where.line, type, true);
        llvm::DIExpression* expression = debug.createExpression();
        if (!llvm::isa<llvm::AllocaInst>(place)) {
            // The address of what a function got is in a register, which is used again.
            llvm::IRBuilder<> entry(allocations);
            Value* slot = entry.CreateAlloca(pointerType);
            builder.CreateStore(place, slot);
            place = slot;
            expression = debug.createExpression({llvm::dwarf::DW_OP_deref});
        }
        debug.insertDeclare(place, variable, expression, llvm::DILocation::get(context, where.line, where.column, debugScope), builder.GetInsertBlock());
    }

    void setLocation(SourceRange range) {
        if (debugScope != nullptr) {
            const LineColumn place = current->file->lineColumn(range.begin);
            builder.SetCurrentDebugLocation(
                llvm::DILocation::get(context, place.line, place.column, debugScope));
        }
    }

    // ------------------------------------------------------------ memory

    Value* allocate(const Type* type, std::string_view name = {}) {
        llvm::IRBuilder<> entry(allocations);
        llvm::AllocaInst* slot = entry.CreateAlloca(lower(type), nullptr, llvm::StringRef(name));
        slot->setAlignment(alignment(type));
        return slot;
    }

    Value* load(const Type* type, Value* from) {
        return builder.CreateAlignedLoad(lower(type), from, alignmentAt(from, type));
    }
    void store(Value* value, Value* to, const Type* type) {
        builder.CreateAlignedStore(value, to, alignmentAt(to, type));
    }
    void copy(Value* to, Value* from, const Type* type) {
        builder.CreateMemCpy(to, alignmentAt(to, type), from, alignmentAt(from, type), sizeOf(type));
    }
    /// The alignment of a place. In a packed struct from C it can be less than
    /// that of the type.
    llvm::Align alignmentAt(const Value* place, const Type* type) {
        const auto known = lessAligned.find(place);
        return known != lessAligned.end() ? std::min(known->second, alignment(type)) : alignment(type);
    }
    bool isLessAligned(const Value* place, const Type* type) { return alignmentAt(place, type) < alignment(type); }
    /// Remembers the alignment of `place`, which has type `type`, if it is low.
    Value* withAlignment(Value* place, const Type* type, llvm::Align align) {
        if (align < alignment(type)) {
            lessAligned[place] = align;
        }
        return place;
    }

    Value* member(const Type* type, Value* base, unsigned index) {
        if (type->is(TypeKind::Struct) && type->structure->hasOwnLayout) {
            const Field& field = type->structure->fields[index];
            Value* place = builder.CreateConstInBoundsGEP1_64(builder.getInt8Ty(), base, field.offset);
            return withAlignment(place, field.type, llvm::commonAlignment(alignmentAt(base, type), field.offset));
        }
        Value* place = builder.CreateStructGEP(lower(type), base, index);
        if (type->is(TypeKind::Struct) && isLessAligned(base, type)) {
            const auto offset = layout.getStructLayout(llvm::cast<llvm::StructType>(lower(type)))->getElementOffset(index);
            withAlignment(place, type->structure->fields[index].type,
                          llvm::commonAlignment(alignmentAt(base, type), offset.getFixedValue()));
        }
        return place;
    }
    /// The bytes that a bit-field touches, as one number, and where they are.
    std::pair<llvm::IntegerType*, Value*> bytesOf(const Field& field, Value* base) {
        const unsigned bytes = (field.firstBit + field.bitCount + 7) / 8;
        return {builder.getIntNTy(bytes * 8), builder.CreateConstInBoundsGEP1_64(builder.getInt8Ty(), base, field.offset)};
    }
    Value* loadBits(const Field& field, Value* base) {
        const auto [whole, place] = bytesOf(field, base);
        Value* bits = builder.CreateLShr(builder.CreateAlignedLoad(whole, place, llvm::Align(1)), field.firstBit);
        return builder.CreateIntCast(builder.CreateTrunc(bits, builder.getIntNTy(field.bitCount)), lower(field.type), field.type->isSigned);
    }
    void storeBits(Value* value, const Field& field, Value* base, SourceRange range) {
        const auto [whole, place] = bytesOf(field, base);
        Value* bits = builder.CreateIntCast(value, builder.getIntNTy(field.bitCount), false);
        setLocation(range);
        if (value->getType()->getIntegerBitWidth() > field.bitCount) {
            require(builder.CreateICmpEQ(builder.CreateIntCast(bits, value->getType(), field.type->isSigned), value), range,
                    std::format("the value does not fit in the {} bits of '{}'", field.bitCount, field.name));
        }
        const APInt mask = APInt::getBitsSet(whole->getBitWidth(), field.firstBit, field.firstBit + field.bitCount);
        Value* others = builder.CreateAnd(builder.CreateAlignedLoad(whole, place, llvm::Align(1)), llvm::ConstantInt::get(context, ~mask));
        Value* moved = builder.CreateShl(builder.CreateZExt(bits, whole), field.firstBit);
        builder.CreateAlignedStore(builder.CreateOr(others, moved), place, llvm::Align(1));
    }

    /// `type` is that of the element.
    Value* element(const Type* type, Value* base, Value* index) {
        return withAlignment(builder.CreateInBoundsGEP(lower(type), base, index), type, alignmentAt(base, type));
    }

    BasicBlock* block(const char* name) { return BasicBlock::Create(context, name, code); }

    /// Goes on in a block that nothing reaches, after code that does not finish.
    void startDeadCode() { builder.SetInsertPoint(block("dead")); }

    // ------------------------------------------------------------ constants

    llvm::GlobalVariable* text(std::string_view bytes) {
        const auto found = strings.find(bytes);
        if (found != strings.end()) {
            return found->second;
        }
        llvm::Constant* data = llvm::ConstantDataArray::getString(context, llvm::StringRef(bytes), true);
        auto* global = new llvm::GlobalVariable(*module, data->getType(), true,
                                                llvm::GlobalValue::PrivateLinkage, data, "text");
        global->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
        global->setAlignment(llvm::Align(1));
        strings.emplace(bytes, global);
        return global;
    }

    struct Part {
        uint64_t offset;
        llvm::Constant* value;
    };
    /// Constants at given places in `size` bytes. Unlike a value in memory, a
    /// constant of LLVM cannot hold data whose type depends on a tag, so the
    /// constants of such types get a type of their own with the same layout.
    llvm::Constant* compose(const std::vector<Part>& parts, uint64_t size) {
        std::vector<llvm::Constant*> pieces;
        uint64_t end = 0;
        const auto pad = [&](uint64_t to) {
            if (to > end) {
                pieces.push_back(llvm::Constant::getNullValue(llvm::ArrayType::get(builder.getInt8Ty(), to - end)));
                end = to;
            }
        };
        for (const Part& part : parts) {
            pad(part.offset);
            pieces.push_back(part.value);
            end += layout.getTypeAllocSize(part.value->getType());
        }
        pad(size);
        return llvm::ConstantStruct::getAnon(context, pieces, true);
    }

    llvm::Constant* structConstant(llvm::StructType* type, const std::vector<llvm::Constant*>& fields) {
        const auto* offsets = layout.getStructLayout(type);
        bool isExact = true;
        std::vector<Part> parts;
        for (unsigned i = 0; i < fields.size(); ++i) {
            isExact &= fields[i]->getType() == type->getElementType(i);
            parts.push_back({offsets->getElementOffset(i), fields[i]});
        }
        return isExact ? llvm::ConstantStruct::get(type, fields) : compose(parts, layout.getTypeAllocSize(type));
    }

    llvm::Constant* constant(const Expr* expr) {
        llvm::Type* type = lower(expr->type);
        switch (expr->kind) {
        case ExprKind::Integer: return llvm::ConstantInt::get(context, *expr->integer);
        case ExprKind::Float: return llvm::ConstantFP::get(context, *expr->real);
        case ExprKind::Null: return llvm::Constant::getNullValue(type);
        case ExprKind::String: {
            llvm::Constant* data = text(expr->text);
            return expr->type->is(TypeKind::Slice)
                       ? llvm::ConstantStruct::get(sliceType, {data, size(expr->text.size())})
                       : data;
        }
        case ExprKind::Function: return codeForC(*expr->function);
        case ExprKind::Address: return constantAddress(expr->a);
        case ExprKind::MakeSlice: return llvm::ConstantStruct::get(sliceType, {constant(expr->a), constant(expr->b)});
        case ExprKind::Variant: {
            const Variant& variant = expr->type->enumeration->variants[expr->index];
            if (!expr->type->enumeration->hasPayload) {
                return tagOf(variant);
            }
            const auto* data = layout.getStructLayout(payloadType(variant));
            const uint64_t start = layout.getStructLayout(llvm::cast<llvm::StructType>(type))->getElementOffset(1);
            std::vector<Part> parts = {{0, tagOf(variant)}};
            for (unsigned i = 0; i < expr->items.size(); ++i) {
                parts.push_back({start + data->getElementOffset(i), constant(expr->items[i])});
            }
            return compose(parts, layout.getTypeAllocSize(type));
        }
        case ExprKind::Struct: {
            const List<Field> known = expr->type->structure->fields;
            if (expr->type->structure->hasOwnLayout) {
                std::vector<Part> parts;
                std::map<uint64_t, uint8_t> bytes;
                for (size_t i = 0; i < expr->items.size(); ++i) {
                    if (expr->items[i] != nullptr && known[i].bitCount != 0) {
                        // Bit-fields can share a byte.
                        const APInt number = llvm::cast<llvm::ConstantInt>(constant(expr->items[i]))->getValue().zextOrTrunc(known[i].bitCount);
                        for (unsigned bit = 0; bit < known[i].bitCount; ++bit) {
                            const unsigned at = known[i].firstBit + bit;
                            bytes[known[i].offset + at / 8] |= static_cast<uint8_t>(number[bit] ? 1u << (at % 8) : 0u);
                        }
                    } else if (expr->items[i] != nullptr) {
                        parts.push_back({known[i].offset, constant(expr->items[i])});
                    }
                }
                for (const auto& [offset, byte] : bytes) {
                    parts.push_back({offset, builder.getInt8(byte)});
                }
                std::ranges::stable_sort(parts, {}, &Part::offset);
                return compose(parts, layout.getTypeAllocSize(type));
            }
            std::vector<llvm::Constant*> fields;
            for (size_t i = 0; i < expr->items.size(); ++i) {
                const Expr* item = expr->items[i];
                fields.push_back(item != nullptr ? constant(item)
                                                 : llvm::Constant::getNullValue(lower(known[i].type)));
            }
            return structConstant(llvm::cast<llvm::StructType>(type), fields);
        }
        case ExprKind::Array: {
            std::vector<llvm::Constant*> elements;
            bool isUniform = true;
            for (const Expr* item : expr->items) {
                elements.push_back(constant(item));
                if (expr->type->is(TypeKind::Vector)) {
                    elements.back() = llvm::cast<llvm::Constant>(builder.CreateZExtOrBitCast(elements.back(), type->getScalarType()));
                }
                isUniform &= elements.back()->getType() == elements[0]->getType();
            }
            if (expr->type->is(TypeKind::Vector)) {
                return llvm::ConstantVector::get(elements);
            }
            if (isUniform) {
                llvm::Type* item = elements.empty() ? lower(expr->type->element) : elements[0]->getType();
                return llvm::ConstantArray::get(llvm::ArrayType::get(item, elements.size()), elements);
            }
            std::vector<Part> parts;
            for (size_t i = 0; i < elements.size(); ++i) {
                parts.push_back({i * sizeOf(expr->type->element), elements[i]});
            }
            return compose(parts, sizeOf(expr->type));
        }
        case ExprKind::Fill: {
            llvm::Constant* value = constant(expr->a);
            if (expr->type->is(TypeKind::Vector)) {
                return llvm::ConstantVector::getSplat(llvm::ElementCount::getFixed(static_cast<unsigned>(expr->type->length)),
                                                      llvm::cast<llvm::Constant>(builder.CreateZExtOrBitCast(value, type->getScalarType())));
            }
            llvm::ArrayType* array = llvm::ArrayType::get(value->getType(), expr->type->length);
            if (value->isNullValue()) {
                return llvm::Constant::getNullValue(array);
            }
            return llvm::ConstantArray::get(
                array, std::vector<llvm::Constant*>(static_cast<size_t>(expr->type->length), value));
        }
        case ExprKind::Convert: {
            llvm::Constant* value = constant(expr->a);
            if (expr->conversion == Conversion::Wrap && !expr->type->isNullable()) {
                return structConstant(llvm::cast<llvm::StructType>(type), {value, builder.getTrue()});
            }
            if (expr->conversion == Conversion::Capture) {
                return llvm::ConstantStruct::get(llvm::cast<llvm::StructType>(type), {forwarder(expr->a->type), value});
            }
            return value;
        }
        default: return llvm::PoisonValue::get(type);
        }
    }

    // ------------------------------------------------------------ traps

    /// Stops the program with a message unless `good` is true.
    void require(Value* good, SourceRange range, std::string_view message) {
        if (!isChecked()) {
            return;
        }
        if (good->getType()->isVectorTy()) {
            good = builder.CreateAndReduce(good); // Of a vector, all must be.
        }
        if (const auto* known = llvm::dyn_cast<llvm::ConstantInt>(good); known != nullptr && known->isOne()) {
            return;
        }
        BasicBlock* fail = block("trap");
        BasicBlock* next = block("ok");
        builder.CreateCondBr(good, next, fail, llvm::MDBuilder(context).createLikelyBranchWeights());
        builder.SetInsertPoint(fail);
        trap(range, message);
        builder.SetInsertPoint(next);
    }

    void trap(SourceRange range, std::string_view message) {
        if (debugMap != nullptr) {
            builder.CreateCall(debuggerFunction("__crucio_debug_trap", {pointerType, sizeType}), {text(message), size(message.size())});
        }
        const LineColumn place = current->file->lineColumn(range.begin);
        if (const Function* handler = program.trapHandler) {
            const auto slice = [&](std::string_view value) {
                return llvm::ConstantStruct::get(sliceType, {llvm::cast<llvm::Constant>(text(value)), size(value.size())});
            };
            const Type* type = handler->parameters[0]->type;
            llvm::Constant* value = llvm::ConstantStruct::get(llvm::cast<llvm::StructType>(lower(type)),
                                                              {slice(message), slice(current->file->path()), builder.getInt32(place.line),
                                                               builder.getInt32(place.column)});
            auto* info = new llvm::GlobalVariable(*module, value->getType(), true, llvm::GlobalValue::PrivateLinkage, value, "crucio.trapInfo");
            info->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
            llvm::CallInst* call = builder.CreateCall(codeOf(*handler), {info});
            call->setAttributes(attributes(handler->type));
            call->setDoesNotReturn();
            builder.CreateUnreachable();
            return;
        }
        const std::string line =
            std::format("{}:{}:{}: trap: {}\n", current->file->path(), place.line, place.column, message);
        builder.CreateCall(trapHandler(), {text(line), size(line.size())})->setDoesNotReturn();
        builder.CreateUnreachable();
    }

    /// Writes a message to the error output and aborts.
    llvm::Function* trapHandler() {
        if (trapFunction != nullptr) {
            return trapFunction;
        }
        llvm::FunctionType* type = llvm::FunctionType::get(builder.getVoidTy(), {pointerType, sizeType}, false);
        trapFunction =
            llvm::Function::Create(type, llvm::GlobalValue::InternalLinkage, "crucio.trap", *module);
        prepare(*trapFunction);
        trapFunction->setDoesNotReturn();
        trapFunction->addFnAttr(llvm::Attribute::Cold);
        trapFunction->addFnAttr(llvm::Attribute::NoInline);
        llvm::IRBuilder<> body(BasicBlock::Create(context, "entry", trapFunction));
        const bool isWindows = module->getTargetTriple().isOSWindows();
        llvm::Type* countType = isWindows ? body.getInt32Ty() : body.getInt64Ty();
        llvm::FunctionCallee abort =
            module->getOrInsertFunction("abort", llvm::FunctionType::get(body.getVoidTy(), false));
        body.CreateCall(writeFunction(), {body.getInt32(2), trapFunction->getArg(0),
                                body.CreateZExtOrTrunc(trapFunction->getArg(1), countType)});
        body.CreateCall(abort)->setDoesNotReturn();
        body.CreateUnreachable();
        return trapFunction;
    }

    // ------------------------------------------------------------ expressions

    /// The address of a place, or of a temporary copy of any other aggregate.
    Value* address(const Expr* expr) {
        switch (expr->kind) {
        case ExprKind::Local: return locals.at(expr->local);
        case ExprKind::Global: return defineGlobal(*expr->global);
        case ExprKind::Temporary: {
            Value* slot = allocate(expr->type);
            into(expr->a, slot);
            locals[expr->local] = slot;
            return slot;
        }
        case ExprKind::Dereference: return value(expr->a);
        case ExprKind::Field:
            return member(expr->a->type, address(expr->a), static_cast<unsigned>(expr->index));
        case ExprKind::Element: {
            Value* base = address(expr->a);
            Value* index = position(expr->b, size(expr->a->type->length), expr->b->range);
            return element(expr->type, base, index);
        }
        case ExprKind::SliceElement: {
            Value* slice = value(expr->a);
            Value* index = position(expr->b, builder.CreateExtractValue(slice, 1), expr->b->range);
            return element(expr->type, builder.CreateExtractValue(slice, 0), index);
        }
        case ExprKind::Convert:
            if (expr->conversion == Conversion::Unwrap && !expr->a->type->isNullable()) {
                return member(expr->a->type, address(expr->a), 0);
            }
            break;
        default: break;
        }
        Value* slot = allocate(expr->type);
        into(expr, slot);
        return slot;
    }

    /// An index as a usize, after checking that it is less than `length`.
    Value* position(const Expr* expr, Value* length, SourceRange range) {
        Value* index = value(expr);
        const unsigned width = std::max(index->getType()->getIntegerBitWidth(), 64u);
        llvm::Type* wide = builder.getIntNTy(width);
        // A negative number turns into a very large one here.
        index = builder.CreateIntCast(index, wide, expr->type->isSigned);
        require(builder.CreateICmpULT(index, builder.CreateZExt(length, wide)), range,
                "index is out of range");
        return builder.CreateTrunc(index, sizeType);
    }

    /// Like position, for the ends of a range, which may be equal to `length`.
    Value* bound(const Expr* expr, Value* length) {
        Value* index = value(expr);
        const unsigned width = std::max(index->getType()->getIntegerBitWidth(), 64u);
        llvm::Type* wide = builder.getIntNTy(width);
        index = builder.CreateIntCast(index, wide, expr->type->isSigned);
        require(builder.CreateICmpULE(index, builder.CreateZExt(length, wide)), expr->range,
                "end of the slice is out of range");
        return builder.CreateTrunc(index, sizeType);
    }

    /// Whether other code cannot change this place while it is being used.
    static bool isStable(const Expr* expr) {
        while (expr->kind == ExprKind::Field) {
            expr = expr->a;
        }
        switch (expr->kind) {
        case ExprKind::Local: return !expr->local->isMutable;
        case ExprKind::Global: return !expr->global->isMutable;
        case ExprKind::Dereference:
        case ExprKind::Element:
        case ExprKind::SliceElement:
        case ExprKind::Convert: return false;
        default: return true; // A temporary value.
        }
    }

    /// The address of an aggregate that stays as it is while more code runs.
    Value* snapshot(const Expr* expr) {
        if (isStable(expr)) {
            Value* place = address(expr);
            if (!isLessAligned(place, expr->type)) {
                return place;
            }
        }
        Value* slot = allocate(expr->type);
        into(expr, slot);
        return slot;
    }

    /// A value to be used later: the address of a copy for an aggregate.
    Value* operand(const Expr* expr) { return isAggregate(expr->type) ? snapshot(expr) : value(expr); }

    /// The rest of a division of numbers with a fraction.
    Value* remainder(Value* left, Value* right) {
        const llvm::Triple& triple = module->getTargetTriple();
        llvm::Type* type = left->getType();
        if (!type->getScalarType()->isFP128Ty() || !triple.isMusl() || !triple.isX86()) {
            return builder.CreateFRem(left, right);
        }
        // LLVM would call `fmodl`, which is for shorter numbers here. See runtime/linux.c.
        llvm::Type* number = type->getScalarType();
        const llvm::FunctionCallee function = module->getOrInsertFunction("__crucio_remainder128", number, number, number);
        if (!type->isVectorTy()) {
            return builder.CreateCall(function, {left, right});
        }
        Value* result = llvm::PoisonValue::get(type);
        for (unsigned i = 0; i < llvm::cast<llvm::FixedVectorType>(type)->getNumElements(); ++i) {
            result = builder.CreateInsertElement(
                result, builder.CreateCall(function, {builder.CreateExtractElement(left, i), builder.CreateExtractElement(right, i)}), i);
        }
        return result;
    }

    /// Memory with the bytes of what `expr` converts, for its own type.
    Value* bytesOf(const Expr* expr) {
        const Type* from = expr->a->type;
        const Type* type = expr->type;
        auto* slot = llvm::cast<llvm::AllocaInst>(allocate(sizeOf(from) > sizeOf(type) ? from : type));
        slot->setAlignment(std::max(alignment(from), alignment(type)));
        into(expr->a, slot);
        return slot;
    }

    /// Writes a value to memory that no other code can reach yet.
    void into(const Expr* expr, Value* to) {
        if (!hasValue(expr->type)) {
            value(expr);
            return;
        }
        if (expr->kind == ExprKind::Uninitialized) {
            if (mode == BuildMode::Debug) {
                // Makes mistakes easier to notice.
                builder.CreateMemSet(to, builder.getInt8(0xAA), sizeOf(expr->type), alignmentAt(to, expr->type));
            }
            return;
        }
        if (!isAggregate(expr->type)) {
            store(value(expr), to, expr->type);
            return;
        }
        const Type* type = expr->type;
        if (isLessAligned(to, type)) {
            Value* slot = allocate(type);
            into(expr, slot);
            copy(to, slot, type);
            return;
        }
        switch (expr->kind) {
        case ExprKind::Local:
        case ExprKind::Global:
        case ExprKind::Dereference:
        case ExprKind::Field:
        case ExprKind::Element:
        case ExprKind::SliceElement:
        case ExprKind::Temporary: copy(to, address(expr), type); return;
        case ExprKind::Null: builder.CreateStore(builder.getFalse(), member(type, to, 1)); return;
        case ExprKind::Convert:
            if (expr->conversion == Conversion::Wrap) {
                into(expr->a, member(type, to, 0));
                builder.CreateStore(builder.getTrue(), member(type, to, 1));
            } else if (expr->conversion == Conversion::Succeed) {
                into(expr->a, member(type, to, 0));
                builder.CreateStore(builder.getFalse(), member(type, to, 2));
            } else if (expr->conversion == Conversion::Reinterpret) {
                copy(to, bytesOf(expr), type);
            } else if (expr->a->type->is(TypeKind::Vector)) {
                builder.CreateAlignedStore(value(expr->a), to, alignmentAt(to, type));
            } else {
                copy(to, address(expr), type);
            }
            return;
        case ExprKind::Struct: {
            std::vector<unsigned> order;
            for (unsigned i = 0; i < expr->items.size(); ++i) {
                if (expr->items[i] != nullptr) {
                    order.push_back(i);
                }
            }
            if (order.size() < expr->items.size() || (type->structure->isForeign && type->structure->hasOwnLayout)) {
                builder.CreateMemSet(to, builder.getInt8(0), type->structure->size, alignment(type));
            }
            std::ranges::stable_sort(order, {}, [&](unsigned i) { return expr->items[i]->range.begin; });
            for (const unsigned i : order) {
                if (const Field& field = type->structure->fields[i]; field.bitCount != 0) {
                    storeBits(value(expr->items[i]), field, to, expr->items[i]->range);
                } else {
                    into(expr->items[i], member(type, to, i));
                }
            }
            return;
        }
        case ExprKind::Array:
            for (size_t i = 0; i < expr->items.size(); ++i) {
                into(expr->items[i], element(type->element, to, size(i)));
            }
            return;
        case ExprKind::Fill: fill(expr, to); return;
        case ExprKind::Variant: {
            const Variant& variant = type->enumeration->variants[expr->index];
            builder.CreateStore(tagOf(variant), to);
            for (unsigned i = 0; i < expr->items.size(); ++i) {
                into(expr->items[i], payloadPart(type, to, variant, i));
            }
            return;
        }
        case ExprKind::Switch: {
            BasicBlock* end = block("switch.end");
            pick(expr, [&](const SwitchBranch& branch) {
                branch.value != nullptr ? into(branch.value, to) : statement(branch.body);
                builder.CreateBr(end);
            });
            builder.SetInsertPoint(end);
            return;
        }
        case ExprKind::Try: copy(to, member(expr->a->type, attempt(expr), 0), type); return;
        case ExprKind::Catch: {
            const Type* result = expr->a->type;
            Value* attempted = operand(expr->a);
            select(
                hasFailed(result, attempted), [&] { recover(expr, attempted, to); },
                [&] { copy(to, member(result, attempted, 0), type); });
            return;
        }
        case ExprKind::Call: call(expr, to); return;
        case ExprKind::If:
            branch(expr->a, [&] { into(expr->b, to); }, [&] { into(expr->c, to); });
            return;
        case ExprKind::Coalesce: {
            const Type* optional = expr->a->type;
            Value* left = address(expr->a);
            Value* isPresent = builder.CreateLoad(builder.getInt1Ty(), member(optional, left, 1));
            select(
                isPresent,
                [&] {
                    const bool staysOptional = type == optional;
                    copy(to, staysOptional ? left : member(optional, left, 0), type);
                },
                [&] { into(expr->b, to); });
            return;
        }
        default: value(expr); return; // Never finishes.
        }
    }

    void fill(const Expr* expr, Value* to) {
        const Type* type = expr->type->element;
        const uint64_t count = expr->type->length;
        Value* item = operand(expr->a);
        if (count == 0) {
            return;
        }
        if (const auto* known = llvm::dyn_cast<llvm::Constant>(item);
            known != nullptr && !isAggregate(type) && known->isNullValue()) {
            builder.CreateMemSet(to, builder.getInt8(0), sizeOf(expr->type), alignment(type));
            return;
        }
        if (!isAggregate(type) && item->getType()->isIntegerTy(8)) {
            builder.CreateMemSet(to, item, count, alignment(type));
            return;
        }
        repeat(size(count), [&](Value* index) {
            Value* slot = element(type, to, index);
            isAggregate(type) ? copy(slot, item, type) : store(item, slot, type);
        });
    }

    /// Runs `body` with 0, 1, ... count - 1.
    template <typename Body>
    void repeat(Value* count, Body body) {
        BasicBlock* before = builder.GetInsertBlock();
        BasicBlock* test = block("repeat");
        BasicBlock* run = block("repeat.body");
        BasicBlock* end = block("repeat.end");
        builder.CreateBr(test);
        builder.SetInsertPoint(test);
        llvm::PHINode* index = builder.CreatePHI(sizeType, 2);
        index->addIncoming(size(0), before);
        builder.CreateCondBr(builder.CreateICmpULT(index, count), run, end);
        builder.SetInsertPoint(run);
        body(index);
        index->addIncoming(builder.CreateNUWAdd(index, size(1)), builder.GetInsertBlock());
        builder.CreateBr(test);
        builder.SetInsertPoint(end);
    }

    template <typename First, typename Second>
    void select(Value* condition, First first, Second second) {
        BasicBlock* yes = block("then");
        BasicBlock* no = block("else");
        BasicBlock* end = block("end");
        builder.CreateCondBr(condition, yes, no);
        builder.SetInsertPoint(yes);
        first();
        builder.CreateBr(end);
        builder.SetInsertPoint(no);
        second();
        builder.CreateBr(end);
        builder.SetInsertPoint(end);
    }
    template <typename First, typename Second>
    void branch(const Expr* condition, First first, Second second) {
        select(value(condition), first, second);
    }

    /// Like select, for two values that become one.
    template <typename First, typename Second>
    Value* choose(Value* condition, const Type* type, First first, Second second) {
        Value* left = nullptr;
        Value* right = nullptr;
        BasicBlock* leftEnd = nullptr;
        BasicBlock* rightEnd = nullptr;
        select(
            condition,
            [&] {
                left = first();
                leftEnd = builder.GetInsertBlock();
            },
            [&] {
                right = second();
                rightEnd = builder.GetInsertBlock();
            });
        if (!hasValue(type)) {
            return nullptr;
        }
        llvm::PHINode* result = builder.CreatePHI(lower(type), 2);
        result->addIncoming(left, leftEnd);
        result->addIncoming(right, rightEnd);
        return result;
    }

    /// A function and the addresses of the variables around it. They stay the
    /// same for as long as the variables live, and so does what is stored here,
    /// however often this runs.
    Value* capture(const Expr* expr) {
        const std::vector<Local*>& variables = expr->function->captures;
        llvm::IRBuilder<> entry(allocations);
        Value* addresses = entry.CreateAlloca(llvm::ArrayType::get(pointerType, variables.size()), nullptr, "captured");
        for (unsigned i = 0; i < variables.size(); ++i) {
            builder.CreateStore(locals.at(variables[i]), builder.CreateConstInBoundsGEP1_64(pointerType, addresses, i));
        }
        Value* made = builder.CreateInsertValue(llvm::PoisonValue::get(lower(expr->type)), codeOf(*expr->function), 0);
        return builder.CreateInsertValue(made, addresses, 1);
    }

    /// Computes an expression that is not an aggregate. Null for void and never.
    Value* value(const Expr* expr) {
        const Type* type = expr->type;
        switch (expr->kind) {
        case ExprKind::Integer:
        case ExprKind::Float:
        case ExprKind::Null:
        case ExprKind::String:
        case ExprKind::Function: return constant(expr);
        case ExprKind::Capture: return capture(expr);
        case ExprKind::Local:
        case ExprKind::Global:
        case ExprKind::Dereference:
        case ExprKind::Field:
        case ExprKind::Element:
        case ExprKind::SliceElement:
        case ExprKind::Temporary: {
            if (const Field* field = bitFieldOf(expr)) {
                return loadBits(*field, address(expr->a));
            }
            Value* place = address(expr);
            return load(type, place);
        }
        case ExprKind::Address: return address(expr->a);
        case ExprKind::ArraySlice:
            return makeSlice(address(expr->a), size(expr->a->type->length));
        case ExprKind::MakeSlice: {
            Value* pointer = value(expr->a);
            Value* length = value(expr->b);
            return makeSlice(pointer, length);
        }
        case ExprKind::SliceOf: return sliceOf(expr);
        case ExprKind::Length: return builder.CreateExtractValue(value(expr->a), 1);
        case ExprKind::Data: return builder.CreateExtractValue(value(expr->a), 0);
        case ExprKind::VolatileRead: {
            Value* pointer = value(expr->a);
            return builder.CreateAlignedLoad(lower(type), pointer, alignment(type), true);
        }
        case ExprKind::VolatileWrite: {
            Value* pointer = value(expr->a);
            Value* number = value(expr->b);
            builder.CreateAlignedStore(number, pointer, alignment(expr->b->type), true);
            return nullptr;
        }
        case ExprKind::Uninitialized: {
            Value* slot = allocate(type);
            into(expr, slot);
            return builder.CreateFreeze(load(type, slot));
        }
        case ExprKind::Offset: {
            Value* pointer = value(expr->a);
            Value* count = value(expr->b);
            return element(type->element, pointer, count);
        }
        case ExprKind::Unary: return unary(expr);
        case ExprKind::Binary: {
            Value* left = operand(expr->a);
            Value* right = operand(expr->b);
            setLocation(expr->range);
            return binary(expr->binary, expr->a->type, left, expr->b, right, expr->range);
        }
        case ExprKind::And:
            return choose(value(expr->a), type, [&] { return value(expr->b); },
                          [&]() -> Value* { return builder.getFalse(); });
        case ExprKind::Or:
            return choose(value(expr->a), type, [&]() -> Value* { return builder.getTrue(); },
                          [&] { return value(expr->b); });
        case ExprKind::Convert: return convert(expr);
        case ExprKind::Call: return call(expr, nullptr);
        case ExprKind::Coalesce: return coalesce(expr);
        case ExprKind::If:
            return choose(value(expr->a), type, [&] { return value(expr->b); },
                          [&] { return value(expr->c); });
        case ExprKind::CallMethod: // Handled by the call around it.
        case ExprKind::Unknown: return nullptr;
        case ExprKind::Jump:
            statement(expr->jump);
            return nullptr;
        case ExprKind::Variant: return tagOf(type->enumeration->variants[expr->index]);
        case ExprKind::Switch: return switchValue(expr);
        case ExprKind::Try: {
            Value* result = attempt(expr);
            return hasValue(type) ? part(expr->a->type, result, 0) : nullptr;
        }
        case ExprKind::Catch: {
            Value* result = operand(expr->a);
            return choose(
                hasFailed(expr->a->type, result), type, [&] { return recover(expr, result, nullptr); },
                [&] { return hasValue(type) ? part(expr->a->type, result, 0) : nullptr; });
        }
        case ExprKind::Never:
            // Its code already ended in a block that nothing reaches.
            value(expr->a);
            return hasValue(type) && !isAggregate(type) ? llvm::PoisonValue::get(lower(type)) : nullptr;
        case ExprKind::Array: {
            Value* vector = llvm::PoisonValue::get(lower(type));
            for (size_t i = 0; i < expr->items.size(); ++i) {
                vector = builder.CreateInsertElement(vector, laneValue(value(expr->items[i]), type), i);
            }
            return vector;
        }
        case ExprKind::Fill:
            return builder.CreateVectorSplat(static_cast<unsigned>(type->length), laneValue(value(expr->a), type));
        case ExprKind::Struct:
        case ExprKind::Type:
        case ExprKind::Error: break;
        }
        return nullptr;
    }

    /// An element as it is in a vector, where a bool is a byte.
    Value* laneValue(Value* element, const Type* vector) {
        return builder.CreateZExtOrBitCast(element, lower(vector)->getScalarType());
    }
    /// The type with as many elements as `value` has, if that is a vector.
    static llvm::Type* withLanes(llvm::Type* type, const Value* value) {
        const auto* vector = llvm::dyn_cast<llvm::FixedVectorType>(value->getType());
        return vector != nullptr ? llvm::FixedVectorType::get(type, vector->getNumElements()) : type;
    }

    // ------------------------------------------------------------ results

    /// One member of an optional or result that is a value or an address. Gives
    /// an address only for an aggregate.
    Value* part(const Type* type, Value* whole, unsigned index) {
        if (!isAggregate(type)) {
            return builder.CreateExtractValue(whole, index);
        }
        const Type* partType = index == 0 ? type->element : type->failure;
        Value* place = member(type, whole, index);
        return isAggregate(partType) ? place : load(partType, place);
    }
    Value* hasFailed(const Type* type, Value* result) {
        return isAggregate(type) ? builder.CreateLoad(builder.getInt1Ty(), member(type, result, 2))
                                 : builder.CreateExtractValue(result, 2);
    }
    Value* errorOf(const Type* type, Value* result) { return part(type, result, 1); }

    /// Computes the operand of `try`, and leaves the function if it failed.
    Value* attempt(const Expr* expr) {
        const Type* type = expr->a->type;
        Value* result = operand(expr->a);
        setLocation(expr->range);
        BasicBlock* failed = block("failed");
        BasicBlock* next = block("worked");
        builder.CreateCondBr(hasFailed(type, result), failed, next,
                             llvm::MDBuilder(context).createUnlikelyBranchWeights());
        builder.SetInsertPoint(failed);
        leaveWithError(type->failure, errorOf(type, result));
        builder.SetInsertPoint(next);
        return result;
    }

    /// Runs the code after `catch`. Writes an aggregate to `to`.
    Value* recover(const Expr* expr, Value* result, Value* to) {
        const Type* failure = expr->a->type->failure;
        Value* error = errorOf(expr->a->type, result);
        Value* slot = allocate(failure, expr->local->name);
        isAggregate(failure) ? copy(slot, error, failure) : store(error, slot, failure);
        showVariable(expr->local, slot);
        if (expr->body != nullptr) {
            statement(expr->body);
        } else if (to != nullptr) {
            into(expr->b, to);
            return nullptr;
        } else {
            return value(expr->b);
        }
        // A block reaches its end only if no value is needed.
        return hasValue(expr->type) && !isAggregate(expr->type) ? llvm::PoisonValue::get(lower(expr->type))
                                                                : nullptr;
    }

    /// Ends the function with a value. Null for void, or if an aggregate is in
    /// its place already.
    void succeed(Value* result) {
        const Type* type = current->result;
        if (!type->is(TypeKind::Result)) {
            result != nullptr ? builder.CreateRet(result) : builder.CreateRetVoid();
            return;
        }
        if (isAggregate(type)) {
            if (result != nullptr) {
                store(result, member(type, resultSlot, 0), type->element);
            }
            builder.CreateStore(builder.getFalse(), member(type, resultSlot, 2));
            builder.CreateRetVoid();
            return;
        }
        Value* whole = llvm::PoisonValue::get(lower(type));
        if (result != nullptr) {
            whole = builder.CreateInsertValue(whole, result, 0);
        }
        builder.CreateRet(builder.CreateInsertValue(whole, builder.getFalse(), 2));
    }

    /// Ends the function with an error: a value, or the address of an aggregate.
    void leaveWithError(const Type* from, Value* error) {
        const Type* type = current->result;
        const Type* to = type->failure;
        if (isAggregate(type)) {
            Value* place = member(type, resultSlot, 1);
            if (isAggregate(to)) {
                joinError(from, error, to, place);
            } else {
                store(joinTag(from, error, to), place, to);
            }
            builder.CreateStore(builder.getTrue(), member(type, resultSlot, 2));
            runDefers(0, true);
            builder.CreateRetVoid();
            return;
        }
        Value* whole = builder.CreateInsertValue(llvm::PoisonValue::get(lower(type)), joinTag(from, error, to), 1);
        whole = builder.CreateInsertValue(whole, builder.getTrue(), 2);
        runDefers(0, true);
        builder.CreateRet(whole);
    }

    /// The variant of a set of errors that stands for one of another type.
    static const Variant& findInSet(const Type* set, const Variant& wanted) {
        return *std::ranges::find_if(set->enumeration->variants, [&](const Variant& variant) {
            return variant.origin == wanted.origin && variant.originIndex == wanted.originIndex;
        });
    }

    /// The tag in the set `to` for an error of the type `from`.
    Value* joinTag(const Type* from, Value* error, const Type* to) {
        Value* tag = loadTag(from, error);
        if (from == to) {
            return tag;
        }
        Value* result = nullptr;
        for (const Variant& variant : from->enumeration->variants) {
            Value* other = tagOf(findInSet(to, variant));
            result = result == nullptr
                         ? other
                         : builder.CreateSelect(builder.CreateICmpEQ(tag, tagOf(variant)), other, result);
        }
        // Without variants there is never an error.
        return result != nullptr ? result : llvm::PoisonValue::get(lower(to->enumeration->tag));
    }

    void joinError(const Type* from, Value* error, const Type* to, Value* place) {
        if (from == to) {
            copy(place, error, to);
            return;
        }
        builder.CreateStore(joinTag(from, error, to), place);
        if (!from->enumeration->hasPayload) {
            return;
        }
        // The data has the same layout, but it may start at another offset.
        uint64_t bytes = 0;
        for (const Variant& variant : from->enumeration->variants) {
            bytes = std::max<uint64_t>(bytes, layout.getTypeAllocSize(payloadType(variant)));
        }
        const llvm::Align least = layout.getABITypeAlign(lower(from->enumeration->tag));
        builder.CreateMemCpy(member(to, place, 1), least, member(from, error, 1), least, bytes);
    }

    // ------------------------------------------------------------ switch

    /// Finds the branch for the value of a switch, and calls `run` with the
    /// insert point in each. `run` must end that block. A branch with a block is
    /// done here, and goes on after the switch if it reaches its end.
    template <typename Run>
    void pick(const Expr* expr, Run run) {
        const Type* type = expr->a->type;
        Value* subject = expr->byAddress ? address(expr->a) : operand(expr->a);
        const bool isEnum = type->is(TypeKind::Enum);
        Value* number = !isEnum ? subject
                        : isAggregate(type) || !expr->byAddress ? loadTag(type, subject)
                                                                : load(type, subject);
        if (!isEnum && expr->byAddress) {
            number = load(type, subject);
        }
        for (size_t i = 0; i < expr->branches.size(); ++i) {
            const SwitchBranch& branch = expr->branches[i];
            const uint32_t outerVariable = lastVariable;
            BasicBlock* match = block("case");
            BasicBlock* next = nullptr;
            // The checker has made sure that every value has a branch, so the
            // last one needs no test.
            if (i + 1 == expr->branches.size()) {
                builder.CreateBr(match);
            } else {
                next = block("next");
                Value* matches = builder.getFalse();
                for (const SwitchCase& item : branch.cases) {
                    matches = builder.CreateOr(matches, matchesCase(type, number, item));
                }
                builder.CreateCondBr(branch.cases.empty() ? builder.getTrue() : matches, match, next);
            }
            builder.SetInsertPoint(match);
            for (const SwitchBinding& binding : branch.bindings) {
                bind(binding, type, subject);
            }
            if (branch.value != nullptr) {
                visit(branch.value->range);
            }
            run(branch);
            lastVariable = outerVariable;
            if (next != nullptr) {
                builder.SetInsertPoint(next);
            }
        }
    }

    Value* matchesCase(const Type* type, Value* number, const SwitchCase& item) {
        if (item.text != nullptr) {
            return equal(type, number, constant(item.text));
        }
        const bool isSigned = withoutEnum(type)->isSigned;
        Value* low = llvm::ConstantInt::get(context, *item.low);
        if (*item.low == *item.high) {
            return builder.CreateICmpEQ(number, low);
        }
        Value* high = llvm::ConstantInt::get(context, *item.high);
        return builder.CreateAnd(isSigned ? builder.CreateICmpSGE(number, low) : builder.CreateICmpUGE(number, low),
                                 isSigned ? builder.CreateICmpSLE(number, high)
                                          : builder.CreateICmpULE(number, high));
    }

    void bind(const SwitchBinding& binding, const Type* type, Value* subject) {
        const Variant& variant = type->enumeration->variants[binding.variant];
        Value* place = payloadPart(type, subject, variant, binding.index);
        const Type* data = binding.local->type;
        Value* slot = allocate(data, binding.local->name);
        if (binding.byPointer) {
            builder.CreateStore(place, slot);
        } else if (isAggregate(data)) {
            copy(slot, place, data);
        } else {
            store(load(data, place), slot, data);
        }
        showVariable(binding.local, slot);
    }

    Value* switchValue(const Expr* expr) {
        const Type* type = expr->type;
        BasicBlock* end = block("switch.end");
        std::vector<std::pair<Value*, BasicBlock*>> results;
        pick(expr, [&](const SwitchBranch& branch) {
            if (branch.value == nullptr) {
                statement(branch.body);
            } else if (isAggregate(branch.value->type)) {
                address(branch.value);
            } else {
                Value* result = value(branch.value);
                if (hasValue(type) && result != nullptr) {
                    results.emplace_back(result, builder.GetInsertBlock());
                    builder.CreateBr(end);
                    return;
                }
            }
            // The end is reached only if no value is needed.
            if (hasValue(type)) {
                builder.CreateUnreachable();
            } else {
                builder.CreateBr(end);
            }
        });
        builder.SetInsertPoint(end);
        if (!hasValue(type)) {
            return nullptr;
        }
        llvm::PHINode* result = builder.CreatePHI(lower(type), static_cast<unsigned>(results.size()));
        for (const auto& [value, from] : results) {
            result->addIncoming(value, from);
        }
        return result;
    }

    Value* makeSlice(Value* pointer, Value* length) {
        Value* slice = llvm::PoisonValue::get(sliceType);
        slice = builder.CreateInsertValue(slice, pointer, 0);
        return builder.CreateInsertValue(slice, length, 1);
    }

    Value* sliceOf(const Expr* expr) {
        Value* slice = value(expr->a);
        Value* pointer = builder.CreateExtractValue(slice, 0);
        Value* length = builder.CreateExtractValue(slice, 1);
        // Both ends run before either is checked against the other.
        Value* low = expr->b != nullptr ? bound(expr->b, length) : size(0);
        Value* high = expr->c != nullptr ? bound(expr->c, length) : length;
        if (expr->b != nullptr && expr->c != nullptr) {
            require(builder.CreateICmpULE(low, high), expr->range, "start of the slice is after its end");
        }
        return makeSlice(element(expr->type->element, pointer, low),
                         builder.CreateSub(high, low, "", !isChecked(), false));
    }

    Value* coalesce(const Expr* expr) {
        const Type* optional = expr->a->type;
        const bool staysOptional = expr->type == optional;
        if (isAggregate(optional)) {
            // The right side does not finish, or the result would be an aggregate.
            Value* left = address(expr->a);
            Value* isPresent = builder.CreateLoad(builder.getInt1Ty(), member(optional, left, 1));
            return choose(isPresent, expr->type, [&]() -> Value* { return nullptr; },
                          [&] { return value(expr->b); });
        }
        Value* left = value(expr->a);
        return choose(isPresent(left, optional), expr->type,
                      [&] { return staysOptional ? left : unwrap(left, optional); },
                      [&] { return value(expr->b); });
    }

    Value* isPresent(Value* optional, const Type* type) {
        return type->isNullable() ? builder.CreateIsNotNull(optional) : builder.CreateExtractValue(optional, 1);
    }
    Value* unwrap(Value* optional, const Type* type) {
        return type->isNullable() ? optional : builder.CreateExtractValue(optional, 0);
    }

    Value* call(const Expr* expr, Value* to) {
        const Expr* callee = expr->a;
        const Type* type = callee->type;
        const bool isMethod = callee->kind == ExprKind::CallMethod;
        const Function* function = callee->kind == ExprKind::Function ? callee->function : nullptr;
        Value* target = isMethod ? nullptr : function != nullptr ? codeOf(*function) : value(callee);
        const bool isVariadic = function != nullptr && function->isVariadic;
        std::vector<Value*> arguments;
        const bool viaMemory = isAggregate(type->element);
        if (viaMemory) {
            arguments.push_back(to != nullptr ? to : allocate(type->element));
        }
        for (const Expr* item : expr->items) {
            arguments.push_back(operand(item));
        }
        setLocation(expr->range);
        if (type->is(TypeKind::Capturing)) {
            arguments.push_back(builder.CreateExtractValue(target, 1));
            target = builder.CreateExtractValue(target, 0);
        }
        if (isMethod) {
            // The value whose type is not known here brings its methods along.
            Value*& self = arguments[viaMemory ? 1 : 0];
            Value* table = builder.CreateExtractValue(self, 1);
            self = builder.CreateExtractValue(self, 0);
            target = builder.CreateLoad(pointerType, builder.CreateConstInBoundsGEP1_64(pointerType, table, callee->index));
        }
        const bool isBridge = function != nullptr && function->isBridge;
        Value* result = nullptr;
        std::vector<const Type*> more; // In place of '...'.
        for (size_t i = type->parameters.size(); isVariadic && i < expr->items.size(); ++i) {
            more.push_back(expr->items[i]->type);
        }
        const bool isHelped = needsClang(type) || std::ranges::any_of(more, hasRulesInC);
        if (isBridge || (isHelped && !isMethod && (function == nullptr || function->isExtern))) {
            result = callC(builder, type, more, isVariadic, target, arguments,
                           [&](const Type* wanted) { return allocate(wanted); }, isBridge);
        } else {
            llvm::CallInst* made = builder.CreateCall(signature(type, isVariadic), target, arguments);
            made->setAttributes(attributes(type));
            result = made;
        }
        if (type->element->is(TypeKind::Never)) {
            builder.CreateUnreachable();
            startDeadCode();
        }
        return viaMemory || !hasValue(type->element) ? nullptr : result;
    }

    Value* unary(const Expr* expr) {
        Value* value = this->value(expr->a);
        setLocation(expr->range);
        if (expr->unary == UnaryOperator::Not && expr->type->is(TypeKind::Vector)) {
            return builder.CreateXor(value, llvm::ConstantInt::get(value->getType(), 1));
        }
        if (expr->unary != UnaryOperator::Negate) {
            return builder.CreateNot(value);
        }
        if (laneOf(expr->type)->is(TypeKind::Float)) {
            return builder.CreateFNeg(value);
        }
        return arithmetic(BinaryOperator::Subtract, expr->type, llvm::ConstantInt::get(value->getType(), 0),
                          value, expr->range);
    }

    /// `+`, `-` and `*` on integers.
    Value* arithmetic(BinaryOperator op, const Type* type, Value* left, Value* right, SourceRange range) {
        const bool isSigned = laneOf(type)->isSigned;
        if (!isChecked()) {
            const bool noUnsigned = !isSigned;
            switch (op) {
            case BinaryOperator::Add: return builder.CreateAdd(left, right, "", noUnsigned, isSigned);
            case BinaryOperator::Subtract: return builder.CreateSub(left, right, "", noUnsigned, isSigned);
            default: return builder.CreateMul(left, right, "", noUnsigned, isSigned);
            }
        }
        using namespace llvm::Intrinsic;
        const ID id = op == BinaryOperator::Add        ? isSigned ? sadd_with_overflow : uadd_with_overflow
                      : op == BinaryOperator::Subtract ? isSigned ? ssub_with_overflow : usub_with_overflow
                      : isSigned                       ? smul_with_overflow
                                                       : umul_with_overflow;
        if (op == BinaryOperator::Multiply && type->is(TypeKind::Vector)) {
            return multiplyLanes(type, id, left, right, range);
        }
        Value* pair = builder.CreateBinaryIntrinsic(id, left, right);
        require(builder.CreateNot(builder.CreateExtractValue(pair, 1)), range,
                std::format("result does not fit in {}", toString(type)));
        return builder.CreateExtractValue(pair, 0);
    }

    /// LLVM 23 gets a multiplication of long vectors that watches for overflow
    /// wrong on ARM, when it does not optimize.
    Value* multiplyLanes(const Type* type, llvm::Intrinsic::ID id, Value* left, Value* right, SourceRange range) {
        const std::string message = std::format("result does not fit in {}", toString(type));
        const Type* lane = type->element;
        if (lane->bits <= 32) {
            llvm::Type* wide = withLanes(builder.getIntNTy(lane->bits * 2), left);
            Value* exact = builder.CreateMul(builder.CreateIntCast(left, wide, lane->isSigned),
                                             builder.CreateIntCast(right, wide, lane->isSigned));
            Value* result = builder.CreateTrunc(exact, left->getType());
            require(builder.CreateICmpEQ(builder.CreateIntCast(result, wide, lane->isSigned), exact), range, message);
            return result;
        }
        Value* result = llvm::PoisonValue::get(left->getType());
        Value* isWrong = builder.getFalse();
        for (uint64_t i = 0; i < type->length; ++i) {
            Value* pair = builder.CreateBinaryIntrinsic(id, builder.CreateExtractElement(left, i), builder.CreateExtractElement(right, i));
            result = builder.CreateInsertElement(result, builder.CreateExtractValue(pair, 0), i);
            isWrong = builder.CreateOr(isWrong, builder.CreateExtractValue(pair, 1));
        }
        require(builder.CreateNot(isWrong), range, message);
        return result;
    }

    Value* division(BinaryOperator op, const Type* type, Value* left, Value* right, SourceRange range) {
        llvm::Type* lowType = left->getType();
        Value* zero = llvm::ConstantInt::get(lowType, 0);
        require(builder.CreateICmpNE(right, zero), range, "division by zero");
        const bool isDivide = op == BinaryOperator::Divide;
        if (!laneOf(type)->isSigned) {
            return isDivide ? builder.CreateUDiv(left, right) : builder.CreateURem(left, right);
        }
        Value* minusOne = llvm::ConstantInt::getSigned(lowType, -1);
        if (!isDivide) {
            // The remainder of a division by -1 is 0, but computing it for the
            // smallest number is undefined in LLVM and stops some processors.
            Value* one = llvm::ConstantInt::get(lowType, 1);
            return builder.CreateSRem(left, builder.CreateSelect(builder.CreateICmpEQ(right, minusOne), one, right));
        }
        Value* smallest = llvm::ConstantInt::get(lowType, APInt::getSignedMinValue(laneOf(type)->bits));
        require(builder.CreateNot(builder.CreateAnd(builder.CreateICmpEQ(left, smallest),
                                                    builder.CreateICmpEQ(right, minusOne))),
                range, std::format("result does not fit in {}", toString(type)));
        return builder.CreateSDiv(left, right);
    }

    /// `type` is the type of the left side, and of the right one except in shifts.
    Value* binary(BinaryOperator op, const Type* type, Value* left, const Expr* rightExpr, Value* right,
                  SourceRange range) {
        using enum BinaryOperator;
        switch (op) {
        case Equal: return equal(type, left, right);
        case NotEqual: return builder.CreateNot(equal(type, left, right));
        case Less:
        case LessEqual:
        case Greater:
        case GreaterEqual: return order(op, type, left, right);
        case BitAnd: return builder.CreateAnd(left, right);
        case BitOr: return builder.CreateOr(left, right);
        case BitXor: return builder.CreateXor(left, right);
        case WrapAdd: return builder.CreateAdd(left, right);
        case WrapSubtract: return builder.CreateSub(left, right);
        case WrapMultiply: return builder.CreateMul(left, right);
        case ShiftLeft:
        case ShiftRight: {
            // As in position, a negative count turns into a large one.
            const Type* lane = laneOf(type);
            const Type* countType = laneOf(rightExpr->type);
            const unsigned width = std::max<unsigned>(lane->bits, countType->bits);
            Value* count = builder.CreateIntCast(right, withLanes(builder.getIntNTy(width), right), countType->isSigned);
            require(builder.CreateICmpULT(count, llvm::ConstantInt::get(count->getType(), lane->bits)), range,
                    std::format("shift of {} by its width or more", withArticle(type)));
            count = builder.CreateTrunc(count, withLanes(lower(lane), count));
            if (type->is(TypeKind::Vector) && !count->getType()->isVectorTy()) {
                count = builder.CreateVectorSplat(static_cast<unsigned>(type->length), count);
            }
            return op == ShiftLeft    ? builder.CreateShl(left, count)
                   : lane->isSigned ? builder.CreateAShr(left, count)
                                      : builder.CreateLShr(left, count);
        }
        default: break;
        }
        if (laneOf(type)->is(TypeKind::Float)) {
            switch (op) {
            case Add: return builder.CreateFAdd(left, right);
            case Subtract: return builder.CreateFSub(left, right);
            case Multiply: return builder.CreateFMul(left, right);
            case Divide: return builder.CreateFDiv(left, right);
            default: return remainder(left, right);
            }
        }
        if (op == Divide || op == Remainder) {
            return division(op, type, left, right, range);
        }
        return arithmetic(op, type, left, right, range);
    }

    Value* order(BinaryOperator op, const Type* type, Value* left, Value* right) {
        using enum BinaryOperator;
        using P = llvm::CmpInst;
        if (type->is(TypeKind::Float)) {
            const auto predicate = op == Less        ? P::FCMP_OLT
                                   : op == LessEqual ? P::FCMP_OLE
                                   : op == Greater   ? P::FCMP_OGT
                                                     : P::FCMP_OGE;
            return builder.CreateFCmp(predicate, left, right);
        }
        const bool isSigned = type->isSigned;
        const auto predicate = op == Less        ? isSigned ? P::ICMP_SLT : P::ICMP_ULT
                               : op == LessEqual ? isSigned ? P::ICMP_SLE : P::ICMP_ULE
                               : op == Greater   ? isSigned ? P::ICMP_SGT : P::ICMP_UGT
                               : isSigned        ? P::ICMP_SGE
                                                 : P::ICMP_UGE;
        return builder.CreateICmp(predicate, left, right);
    }

    /// Compares two values, or the aggregates at two addresses.
    Value* equal(const Type* type, Value* left, Value* right) {
        switch (type->kind) {
        case TypeKind::Bool:
        case TypeKind::Integer:
        case TypeKind::Character:
        case TypeKind::Function:
        case TypeKind::Pointer: return builder.CreateICmpEQ(left, right);
        case TypeKind::Enum:
            if (!isAggregate(type)) {
                return builder.CreateICmpEQ(left, right);
            }
            break;
        case TypeKind::Float: return builder.CreateFCmpOEQ(left, right);
        case TypeKind::Vector: return builder.CreateAndReduce(equal(type->element, left, right));
        case TypeKind::Optional:
            if (type->isNullable()) {
                return builder.CreateICmpEQ(left, right);
            }
            // The usual test against null needs no comparison of contents, which
            // the type may not even have.
            if (!isAggregate(type)) {
                for (auto [known, other] : {std::pair(left, right), std::pair(right, left)}) {
                    if (const auto* literal = llvm::dyn_cast<llvm::Constant>(known);
                        literal != nullptr && literal->isNullValue()) {
                        return builder.CreateNot(builder.CreateExtractValue(other, 1));
                    }
                }
            }
            break;
        default: break;
        }
        return builder.CreateCall(comparison(type), {left, right});
    }

    llvm::Function* comparison(const Type* type) {
        llvm::Function*& result = comparisons[type];
        if (result == nullptr) {
            llvm::Type* parameter = isAggregate(type) ? pointerType : lower(type);
            result = llvm::Function::Create(
                llvm::FunctionType::get(builder.getInt1Ty(), {parameter, parameter}, false),
                llvm::GlobalValue::InternalLinkage, "crucio.equal." + toString(type), *module);
            prepare(*result);
            pendingComparisons.emplace_back(type, result);
        }
        return result;
    }

    /// Whether two values are equal exactly when their bytes are.
    static bool comparesAsBytes(const Type* type) {
        type = withoutEnum(type);
        return type->is(TypeKind::Integer) || type->is(TypeKind::Character) || type->is(TypeKind::Pointer) ||
               type->is(TypeKind::Bool);
    }

    void defineComparison(const Type* type, llvm::Function* function) {
        begin(*function);
        Value* left = function->getArg(0);
        Value* right = function->getArg(1);
        BasicBlock* different = block("different");
        const auto check = [&](Value* good) {
            BasicBlock* next = block("same");
            builder.CreateCondBr(good, next, different);
            builder.SetInsertPoint(next);
        };
        const auto compare = [&](const Type* partType, Value* a, Value* b) {
            const bool inMemory = isAggregate(partType);
            Value* first = inMemory ? a : load(partType, a);
            Value* second = inMemory ? b : load(partType, b);
            check(equal(partType, first, second));
        };
        const auto elements = [&](const Type* elementType, Value* a, Value* b, Value* count) {
            if (comparesAsBytes(elementType)) {
                llvm::FunctionCallee compareBytes = module->getOrInsertFunction(
                    "memcmp", llvm::FunctionType::get(builder.getInt32Ty(), {pointerType, pointerType, sizeType},
                                                      false));
                Value* bytes = builder.CreateMul(count, size(sizeOf(elementType)));
                check(builder.CreateIsNull(builder.CreateCall(compareBytes, {a, b, bytes})));
                return;
            }
            repeat(count, [&](Value* index) {
                compare(elementType, element(elementType, a, index), element(elementType, b, index));
            });
        };
        switch (type->kind) {
        case TypeKind::Struct:
            for (unsigned i = 0; i < type->structure->fields.size(); ++i) {
                const Field& field = type->structure->fields[i];
                if (field.bitCount != 0) {
                    check(builder.CreateICmpEQ(loadBits(field, left), loadBits(field, right)));
                } else {
                    compare(field.type, member(type, left, i), member(type, right, i));
                }
            }
            break;
        case TypeKind::Array: elements(type->element, left, right, size(type->length)); break;
        case TypeKind::Slice: {
            Value* length = builder.CreateExtractValue(left, 1);
            check(builder.CreateICmpEQ(length, builder.CreateExtractValue(right, 1)));
            elements(type->element, builder.CreateExtractValue(left, 0), builder.CreateExtractValue(right, 0),
                     length);
            break;
        }
        case TypeKind::Optional: {
            const bool inMemory = isAggregate(type);
            const auto flag = [&](Value* optional) -> Value* {
                return inMemory ? builder.CreateLoad(builder.getInt1Ty(), member(type, optional, 1))
                                : builder.CreateExtractValue(optional, 1);
            };
            Value* isPresent = flag(left);
            check(builder.CreateICmpEQ(isPresent, flag(right)));
            BasicBlock* absent = block("absent");
            BasicBlock* present = block("present");
            builder.CreateCondBr(isPresent, present, absent);
            builder.SetInsertPoint(absent);
            builder.CreateRet(builder.getTrue());
            builder.SetInsertPoint(present);
            if (inMemory) {
                compare(type->element, member(type, left, 0), member(type, right, 0));
            } else {
                check(equal(type->element, builder.CreateExtractValue(left, 0),
                            builder.CreateExtractValue(right, 0)));
            }
            break;
        }
        case TypeKind::Enum: {
            Value* tag = loadTag(type, left);
            check(builder.CreateICmpEQ(tag, loadTag(type, right)));
            for (const Variant& variant : type->enumeration->variants) {
                if (variant.payload.empty()) {
                    continue;
                }
                BasicBlock* match = block("match");
                BasicBlock* next = block("next");
                builder.CreateCondBr(builder.CreateICmpEQ(tag, tagOf(variant)), match, next);
                builder.SetInsertPoint(match);
                for (unsigned i = 0; i < variant.payload.size(); ++i) {
                    compare(variant.payload[i], payloadPart(type, left, variant, i),
                            payloadPart(type, right, variant, i));
                }
                builder.CreateRet(builder.getTrue());
                builder.SetInsertPoint(next);
            }
            break;
        }
        default: break;
        }
        builder.CreateRet(builder.getTrue());
        builder.SetInsertPoint(different);
        builder.CreateRet(builder.getFalse());
        finish();
    }

    // ------------------------------------------------------------ conversions

    Value* convert(const Expr* expr) {
        const Type* from = withoutEnum(expr->a->type);
        const Type* to = withoutEnum(expr->type);
        if (expr->conversion == Conversion::Unwrap && isAggregate(from)) {
            return load(to, address(expr));
        }
        if (from->is(TypeKind::Array)) { // To a vector with the same elements.
            Value* place = address(expr->a);
            return builder.CreateAlignedLoad(lower(to), place, alignmentAt(place, from));
        }
        const auto isPlain = [](const Type* one) {
            return laneOf(one)->isNumber() || one->is(TypeKind::Character) || one->is(TypeKind::Pointer) || one->isNullable();
        };
        // A vector of three elements takes the space of four, but LLVM sees only three.
        const auto hasSameBits = [&] { return layout.getTypeSizeInBits(lower(from)) == layout.getTypeSizeInBits(lower(to)); };
        if (expr->conversion == Conversion::Reinterpret && (!isPlain(from) || !isPlain(to) || !hasSameBits())) {
            return load(expr->type, bytesOf(expr));
        }
        Value* value = this->value(expr->a);
        llvm::Type* type = lower(to);
        setLocation(expr->range);
        switch (expr->conversion) {
        case Conversion::Widen:
            return from->is(TypeKind::Float) ? builder.CreateFPExt(value, type)
                                             : builder.CreateIntCast(value, type, from->isSigned);
        case Conversion::Truncate: return builder.CreateTrunc(value, type);
        case Conversion::Relax: return value;
        case Conversion::Capture: {
            Value* made = builder.CreateInsertValue(llvm::PoisonValue::get(type), forwarder(from), 0);
            return builder.CreateInsertValue(made, value, 1);
        }
        case Conversion::Implement: {
            Value* pointer = builder.CreateInsertValue(llvm::PoisonValue::get(type), value, 0);
            return builder.CreateInsertValue(pointer, defineTable(*expr->table), 1);
        }
        case Conversion::Reinterpret:
            if (value->getType()->isPointerTy() != type->isPointerTy()) {
                // LLVM only knows this step for whole numbers.
                llvm::Type* number = builder.getIntNTy(static_cast<unsigned>(module->getDataLayout().getPointerSizeInBits()));
                value = value->getType()->isPointerTy() ? builder.CreatePtrToInt(value, number) : builder.CreateBitCast(value, number);
            }
            return builder.CreateBitOrPointerCast(value, type);
        case Conversion::Unwrap: return unwrap(value, from);
        case Conversion::Wrap: {
            if (to->isNullable()) {
                return value;
            }
            Value* optional = builder.CreateInsertValue(llvm::PoisonValue::get(type), value, 0);
            return builder.CreateInsertValue(optional, builder.getTrue(), 1);
        }
        case Conversion::Succeed: {
            Value* result = builder.CreateInsertValue(llvm::PoisonValue::get(type), value, 0);
            return builder.CreateInsertValue(result, builder.getFalse(), 2);
        }
        case Conversion::Cast: break;
        }
        if (expr->type->is(TypeKind::Enum)) {
            return integerToEnum(value, from, expr);
        }
        if (laneOf(from)->is(TypeKind::Float)) {
            return laneOf(to)->is(TypeKind::Float) ? builder.CreateFPCast(value, type) : realToInteger(value, laneOf(from), expr);
        }
        if (laneOf(to)->is(TypeKind::Float)) {
            return laneOf(from)->isSigned ? builder.CreateSIToFP(value, type) : builder.CreateUIToFP(value, type);
        }
        if (!from->is(TypeKind::Bool)) {
            checkRange(value, laneOf(from), expr);
        }
        return builder.CreateIntCast(value, type, laneOf(from)->isSigned);
    }

    Value* integerToEnum(Value* value, const Type* from, const Expr* expr) {
        const EnumInfo& info = *expr->type->enumeration;
        const unsigned width = std::max(from->bits, info.tag->bits) + 1u;
        Value* wide = builder.CreateIntCast(value, builder.getIntNTy(width), from->isSigned);
        Value* isKnown = builder.getFalse();
        for (const Variant& variant : info.variants) {
            Value* number = llvm::ConstantInt::get(context, variant.value->extend(width));
            isKnown = builder.CreateOr(isKnown, builder.CreateICmpEQ(wide, number));
        }
        require(isKnown, expr->range, std::format("no value of {} has this number", info.name));
        return builder.CreateTrunc(wide, lower(info.tag));
    }

    static std::string castMessage(const Type* to) {
        return std::format("value does not fit in {}", toString(to));
    }

    /// Checks that an integer or character fits in the type of a cast.
    void checkRange(Value* value, const Type* from, const Expr* expr) {
        // Every variant of a known enum may fit, but this is checked as for the
        // integer that holds it.
        const Type* to = laneOf(expr->type);
        // One more bit than either type has, to compare all numbers as signed.
        const unsigned width = std::max(from->bits, to->bits) + 1u;
        const auto smallest = [&](const Type* type) {
            return type->isSigned ? APInt::getSignedMinValue(type->bits).sext(width) : APInt(width, 0);
        };
        const auto largest = [&](const Type* type) {
            if (type->is(TypeKind::Character) && type->bits == 32) {
                return APInt(width, 0x10FFFF);
            }
            return type->isSigned ? APInt::getSignedMaxValue(type->bits).sext(width)
                                  : APInt::getMaxValue(type->bits).zext(width);
        };
        const auto limit = [&](const APInt& number) {
            return llvm::ConstantInt::get(value->getType(), number.trunc(from->bits));
        };
        Value* good = llvm::ConstantInt::get(withLanes(builder.getInt1Ty(), value), 1);
        if (largest(to).slt(largest(from))) {
            Value* high = limit(largest(to));
            good = from->isSigned ? builder.CreateICmpSLE(value, high) : builder.CreateICmpULE(value, high);
        }
        if (smallest(to).sgt(smallest(from))) {
            good = builder.CreateAnd(good, builder.CreateICmpSGE(value, limit(smallest(to))));
        }
        if (to->is(TypeKind::Character) && to->bits == 32 && from->bits >= 16 && !from->is(TypeKind::Character)) {
            good = builder.CreateAnd(good, isNotSurrogate(value));
        } else if (to->is(TypeKind::Character) && to->bits == 32 && from->bits == 16) {
            good = isNotSurrogate(value);
        }
        require(good, expr->range, castMessage(expr->type));
    }

    /// Surrogates are halves of characters in UTF-16, and no characters.
    Value* isNotSurrogate(Value* character) {
        llvm::Type* type = character->getType();
        const auto number = [&](uint64_t bits) {
            return llvm::ConstantInt::get(type, APInt(type->getIntegerBitWidth(), bits));
        };
        return builder.CreateICmpUGE(builder.CreateSub(character, number(0xD800)), number(0x800));
    }

    Value* realToInteger(Value* value, const Type* from, const Expr* expr) {
        const Type* to = laneOf(expr->type);
        const llvm::fltSemantics& format = semantics(from);
        const auto real = [&](const APFloat& number) { return llvm::ConstantFP::get(value->getType(), number); };
        // The fraction is dropped, so every value above `smallest - 1` and below
        // `largest + 1` fits. Comparing with NaN is false, which is right too.
        const unsigned width = to->bits + 2u;
        const APInt smallest = to->isSigned ? APInt::getSignedMinValue(to->bits).sext(width) : APInt(width, 0);
        const APInt pastEnd = APInt::getOneBitSet(width, to->isSigned ? to->bits - 1u : to->bits);
        APFloat low(format);
        const auto status = low.convertFromAPInt(smallest - 1, true, APFloat::rmTowardNegative);
        Value* good = nullptr;
        if (status == APFloat::opInexact) {
            // `smallest` is a power of two, which every format can hold.
            APFloat exact(format);
            exact.convertFromAPInt(smallest, true, APFloat::rmNearestTiesToEven);
            good = builder.CreateFCmpOGE(value, real(exact));
        } else {
            good = builder.CreateFCmpOGT(value, real(low));
        }
        APFloat high(format);
        high.convertFromAPInt(pastEnd, true, APFloat::rmTowardPositive);
        good = builder.CreateAnd(good, builder.CreateFCmpOLT(value, real(high)));
        require(good, expr->range, castMessage(expr->type));
        llvm::Type* type = lower(expr->type);
        return to->isSigned ? builder.CreateFPToSI(value, type) : builder.CreateFPToUI(value, type);
    }

    // ------------------------------------------------------------ statements

    void statement(const Stmt* stmt) {
        const uint32_t outerVariable = lastVariable;
        makeStatement(stmt);
        if (stmt->kind != StmtKind::Local) {
            lastVariable = outerVariable;
        }
    }

    void makeStatement(const Stmt* stmt) {
        setLocation(stmt->range);
        // A loop stops at its condition each time, and what is deferred only when it runs.
        if (stmt->kind != StmtKind::Block && stmt->kind != StmtKind::While && stmt->kind != StmtKind::Defer) {
            visit(stmt->range);
        }
        switch (stmt->kind) {
        case StmtKind::Block:
        {
            llvm::DILocalScope* const outer = debugScope;
            if (debugScope != nullptr) {
                const LineColumn place = current->file->lineColumn(stmt->range.begin);
                debugScope = debug.createLexicalBlock(debugScope, debugFileOf(current->file), place.line, place.column);
            }
            scopes.emplace_back();
            for (const Stmt* inner : stmt->statements) {
                statement(inner);
            }
            runDefers(scopes.size() - 1);
            scopes.pop_back();
            debugScope = outer;
            break;
        }
        case StmtKind::Local: {
            Value* slot = allocate(stmt->local->type, stmt->local->name);
            into(stmt->value, slot);
            showVariable(stmt->local, slot);
            break;
        }
        case StmtKind::Assign: assign(stmt); break;
        case StmtKind::Asm: assembly(stmt); break;
        case StmtKind::Expr:
            isAggregate(stmt->value->type) ? static_cast<void>(address(stmt->value))
                                           : static_cast<void>(value(stmt->value));
            break;
        case StmtKind::If:
            branch(stmt->value, [&] { statement(stmt->body); },
                   [&] {
                       if (stmt->elseBody != nullptr) {
                           statement(stmt->elseBody);
                       }
                   });
            break;
        case StmtKind::While: {
            BasicBlock* test = block("while");
            BasicBlock* body = block("while.body");
            BasicBlock* end = block("while.end");
            builder.CreateBr(test);
            builder.SetInsertPoint(test);
            visit(stmt->range);
            Value* condition = value(stmt->value);
            builder.CreateCondBr(condition, body, end);
            builder.SetInsertPoint(body);
            loops[stmt] = {test, end, scopes.size()};
            statement(stmt->body);
            builder.CreateBr(test);
            builder.SetInsertPoint(end);
            break;
        }
        case StmtKind::ForRange: forRange(stmt); break;
        case StmtKind::ForEach: forEach(stmt); break;
        case StmtKind::Return: giveBack(stmt); break;
        case StmtKind::Fail: {
            const Type* failure = stmt->value->type;
            leaveWithError(failure, operand(stmt->value));
            startDeadCode();
            break;
        }
        case StmtKind::Break:
        case StmtKind::Continue: {
            const Loop loop = loops.at(stmt->loop);
            runDefers(loop.scopeCount);
            builder.CreateBr(stmt->kind == StmtKind::Break ? loop.end : loop.next);
            startDeadCode();
            break;
        }
        case StmtKind::Defer: scopes.back().push_back(stmt); break;
        }
    }

    /// Runs what was deferred in all scopes from `first` on, latest first. The
    /// scopes stay open, because this may be only one of several ways out.
    void runDefers(size_t first, bool isError = false) {
        for (size_t scope = scopes.size(); scope-- > first;) {
            // A copy, because a deferred block opens scopes of its own.
            const std::vector<const Stmt*> defers = scopes[scope];
            for (size_t i = defers.size(); i-- > 0;) {
                if (isError || !defers[i]->onErrorOnly) {
                    statement(defers[i]->body);
                }
            }
        }
    }

    void assign(const Stmt* stmt) {
        const Type* type = stmt->target->type;
        if (const Field* field = bitFieldOf(stmt->target)) {
            Value* base = address(stmt->target->a);
            Value* old = stmt->isCompound ? loadBits(*field, base) : nullptr;
            Value* made = value(stmt->value);
            setLocation(stmt->range);
            if (stmt->isCompound) {
                made = binary(stmt->binary, type, old, stmt->value, made, stmt->range);
            }
            storeBits(made, *field, base, stmt->range);
            return;
        }
        // The place is found first, as it is written first.
        Value* to = address(stmt->target);
        if (stmt->isCompound) {
            Value* left = load(type, to);
            Value* right = value(stmt->value);
            setLocation(stmt->range);
            store(binary(stmt->binary, type, left, stmt->value, right, stmt->range), to, type);
            return;
        }
        if (!isAggregate(type)) {
            Value* from = value(stmt->value);
            store(from, to, type);
            return;
        }
        // The new value may be made from the old one.
        copy(to, address(stmt->value), type);
    }

    /// The class of registers that "reg" stands for, or one register.
    std::string constraint(const AssemblyOperand& operand) {
        if (operand.place != "reg") {
            return std::format("{{{}}}", operand.place);
        }
        const bool isReal = operand.value->type->is(TypeKind::Vector) || operand.value->type->is(TypeKind::Float);
        return !isReal ? "r" : module->getTargetTriple().isX86() ? "x" : "w";
    }

    void assembly(const Stmt* stmt) {
        const bool isX86 = module->getTargetTriple().isX86();
        // Small integers get a whole register on ARM, as C does it.
        const auto registerType = [&](const Type* type) {
            const bool isSmall = !isX86 && (type->is(TypeKind::Integer) || type->is(TypeKind::Character)) && type->bits < 32;
            return isSmall ? builder.getInt32Ty() : lower(type);
        };
        const auto widenedTo = [&](Value* value, const Type* type) {
            llvm::Type* wanted = registerType(type);
            return wanted == value->getType() ? value : builder.CreateIntCast(value, wanted, type->isSigned);
        };
        std::vector<std::string> outputs;
        std::vector<std::string> inputs;
        std::vector<std::string> changed;
        std::vector<llvm::Type*> results;
        std::vector<Value*> arguments;
        std::vector<std::pair<Value*, const Type*>> places;
        // LLVM counts the outputs first.
        std::vector<size_t> numbers(stmt->operands.size());
        size_t outputCount = 0;
        for (const AssemblyOperand& operand : stmt->operands) {
            outputCount += operand.kind == AsmOperand::Kind::Out || operand.kind == AsmOperand::Kind::InOut;
        }
        for (size_t i = 0; i < stmt->operands.size(); ++i) {
            const AssemblyOperand& operand = stmt->operands[i];
            if (operand.kind == AsmOperand::Kind::Clobber) {
                changed.push_back(std::format("~{{{}}}", operand.place));
                continue;
            }
            const Type* type = operand.value->type;
            if (operand.kind == AsmOperand::Kind::In) {
                numbers[i] = outputCount + inputs.size();
                inputs.push_back(constraint(operand));
                arguments.push_back(widenedTo(value(operand.value), type));
                continue;
            }
            numbers[i] = outputs.size();
            Value* place = address(operand.value);
            places.emplace_back(place, type);
            results.push_back(registerType(type));
            // The code may write an output before it has read all inputs. Who names
            // the registers knows whether that matters.
            outputs.push_back((operand.kind == AsmOperand::Kind::Out && operand.place == "reg" ? "=&" : "=") + constraint(operand));
        }
        for (size_t i = 0; i < stmt->operands.size(); ++i) {
            if (stmt->operands[i].kind == AsmOperand::Kind::InOut) {
                const auto& [place, type] = places[numbers[i]];
                inputs.push_back(std::to_string(numbers[i]));
                arguments.push_back(widenedTo(load(type, place), type));
            }
        }
        for (const char* flags : {"dirflag", "fpsr", "flags"}) {
            if (isX86) {
                changed.push_back(std::format("~{{{}}}", flags));
            }
        }
        if (!isX86) {
            changed.emplace_back("~{cc}");
        }
        std::string constraints;
        for (const auto* list : {&outputs, &inputs, &changed}) {
            for (const std::string& each : *list) {
                constraints += (constraints.empty() ? "" : ",") + each;
            }
        }
        std::vector<llvm::Type*> parameters;
        for (const Value* argument : arguments) {
            parameters.push_back(argument->getType());
        }
        llvm::Type* result = results.empty()       ? builder.getVoidTy()
                             : results.size() == 1 ? results[0]
                                                   : llvm::StructType::get(context, results);
        llvm::InlineAsm* instructions = llvm::InlineAsm::get(llvm::FunctionType::get(result, parameters, false),
                                                     assemblyText(stmt, numbers, isX86), constraints, true, false,
                                                     isX86 ? llvm::InlineAsm::AD_Intel : llvm::InlineAsm::AD_ATT);
        setLocation(stmt->range);
        llvm::CallInst* call = builder.CreateCall(instructions, arguments);
        // Errors in the code come up when the object file is written.
        llvm::NamedMDNode* known = module->getOrInsertNamedMetadata(assemblyPlaces);
        call->setMetadata("srcloc", llvm::MDNode::get(context, llvm::ConstantAsMetadata::get(builder.getInt64(known->getNumOperands() + 1))));
        const LineColumn where = current->file->lineColumn(stmt->range.begin);
        known->addOperand(llvm::MDNode::get(context, llvm::MDString::get(context, std::format("{}:{}:{}", current->file->path(), where.line, where.column))));
        for (size_t i = 0; i < places.size(); ++i) {
            const auto& [place, type] = places[i];
            Value* made = results.size() == 1 ? call : builder.CreateExtractValue(call, static_cast<unsigned>(i));
            store(made->getType() == lower(type) ? made : builder.CreateTrunc(made, lower(type)), place, type);
        }
    }

    /// The code with its operands as LLVM writes them.
    static std::string assemblyText(const Stmt* stmt, const std::vector<size_t>& numbers, bool isX86) {
        std::string text;
        for (size_t at = 0; at < stmt->code.size(); ++at) {
            const char letter = stmt->code[at];
            const std::optional<AssemblyReference> found = letter == '{' ? readReference(stmt->code, at) : std::nullopt;
            if (!found) {
                text += letter == '$' ? "$$" : std::string(1, letter);
                continue;
            }
            const Type* type = stmt->operands[found->operand].value->type;
            // ARM has several names for a register, one for each size.
            const char natural = isX86 || type->is(TypeKind::Vector) || type->is(TypeKind::Pointer) || type->isNullable() ? '\0'
                                 : type->is(TypeKind::Float) ? (type->bits == 16 ? 'h' : type->bits == 32 ? 's' : 'd')
                                 : type->bits <= 32 && type->bits != 0 ? 'w'
                                                                       : '\0';
            const char modifier = found->modifier != 0 ? found->modifier : natural;
            text += modifier == '\0' ? std::format("${{{}}}", numbers[found->operand])
                                     : std::format("${{{}:{}}}", numbers[found->operand], modifier);
            at += found->length - 1;
        }
        return text;
    }

    void giveBack(const Stmt* stmt) {
        const Type* type = current->success;
        Value* result = nullptr;
        if (stmt->value != nullptr && isAggregate(type)) {
            into(stmt->value, current->isFallible ? member(current->result, resultSlot, 0) : resultSlot);
        } else if (stmt->value != nullptr) {
            result = value(stmt->value);
        }
        runDefers(0);
        succeed(hasValue(type) ? result : nullptr);
        startDeadCode();
    }

    void forRange(const Stmt* stmt) {
        const Type* type = stmt->local->type;
        llvm::Type* number = lower(type);
        Value* low = value(stmt->value);
        Value* high = value(stmt->end);
        Value* counter = allocate(type);
        Value* item = allocate(type, stmt->local->name);
        store(low, counter, type);
        BasicBlock* test = block("for");
        BasicBlock* body = block("for.body");
        BasicBlock* next = block("for.next");
        BasicBlock* end = block("for.end");
        using enum BinaryOperator;
        // An inclusive range may end at the largest number of its type, so the
        // counter must not be moved past the end.
        if (stmt->isInclusive) {
            builder.CreateCondBr(order(LessEqual, type, low, high), body, end);
        } else {
            builder.CreateBr(test);
        }
        builder.SetInsertPoint(test);
        if (stmt->isInclusive) {
            // Reached only from `next`, when there is one more number.
            builder.CreateBr(body);
        } else {
            builder.CreateCondBr(order(Less, type, load(type, counter), high), body, end);
        }
        builder.SetInsertPoint(body);
        store(load(type, counter), item, type);
        showVariable(stmt->local, item);
        loops[stmt] = {next, end, scopes.size()};
        statement(stmt->body);
        builder.CreateBr(next);
        builder.SetInsertPoint(next);
        Value* last = load(type, counter);
        BasicBlock* advance = block("for.advance");
        if (stmt->isInclusive) {
            builder.CreateCondBr(builder.CreateICmpEQ(last, high), end, advance);
        } else {
            builder.CreateBr(advance);
        }
        builder.SetInsertPoint(advance);
        Value* following = builder.CreateAdd(last, llvm::ConstantInt::get(number, 1), "", !type->isSigned,
                                             type->isSigned);
        if (type->is(TypeKind::Character) && type->bits == 32) {
            // Steps over the surrogates, which a char32 never holds.
            following = builder.CreateSelect(
                builder.CreateICmpEQ(following, llvm::ConstantInt::get(number, 0xD800)),
                llvm::ConstantInt::get(number, 0xE000), following);
        }
        store(following, counter, type);
        builder.CreateBr(test);
        builder.SetInsertPoint(end);
    }

    void forEach(const Stmt* stmt) {
        const Type* type = stmt->value->type->element;
        Value* slice = nullptr;
        if (stmt->value->kind == ExprKind::ArraySlice && !stmt->byPointer) {
            // Loops over the array as it was when the loop started.
            const Expr* array = stmt->value->a;
            const bool viaPointer = array->kind == ExprKind::Dereference;
            slice = makeSlice(viaPointer ? address(array) : snapshot(array), size(array->type->length));
        } else {
            slice = value(stmt->value);
        }
        Value* data = builder.CreateExtractValue(slice, 0);
        Value* length = builder.CreateExtractValue(slice, 1);
        Value* counter = allocateSize();
        Value* indexSlot = allocateSize();
        Value* item = allocate(stmt->local->type, stmt->local->name);
        builder.CreateStore(size(0), counter);
        BasicBlock* test = block("for");
        BasicBlock* body = block("for.body");
        BasicBlock* next = block("for.next");
        BasicBlock* end = block("for.end");
        builder.CreateBr(test);
        builder.SetInsertPoint(test);
        builder.CreateCondBr(builder.CreateICmpULT(builder.CreateLoad(sizeType, counter), length), body, end);
        builder.SetInsertPoint(body);
        Value* index = builder.CreateLoad(sizeType, counter);
        Value* place = element(type, data, index);
        if (stmt->byPointer) {
            builder.CreateStore(place, item);
        } else if (isAggregate(type)) {
            copy(item, place, type);
        } else {
            store(load(type, place), item, type);
        }
        showVariable(stmt->local, item);
        if (stmt->index != nullptr) {
            builder.CreateStore(index, indexSlot);
            showVariable(stmt->index, indexSlot);
        }
        loops[stmt] = {next, end, scopes.size()};
        statement(stmt->body);
        builder.CreateBr(next);
        builder.SetInsertPoint(next);
        builder.CreateStore(builder.CreateNUWAdd(builder.CreateLoad(sizeType, counter), size(1)), counter);
        builder.CreateBr(test);
        builder.SetInsertPoint(end);
    }

    Value* allocateSize() { return llvm::IRBuilder<>(allocations).CreateAlloca(sizeType); }
};

void optimize(llvm::Module& module, llvm::TargetMachine& target, const TargetOptions& options) {
    const BuildMode mode = options.mode;
    llvm::LoopAnalysisManager loops;
    llvm::FunctionAnalysisManager functions;
    llvm::CGSCCAnalysisManager components;
    llvm::ModuleAnalysisManager modules;
    llvm::PassBuilder passes(&target);
    passes.registerModuleAnalyses(modules);
    passes.registerCGSCCAnalyses(components);
    passes.registerFunctionAnalyses(functions);
    passes.registerLoopAnalyses(loops);
    passes.crossRegisterProxies(loops, functions, components, modules);
    using Level = llvm::OptimizationLevel;
    llvm::ModulePassManager pipeline = mode == BuildMode::Debug ? passes.buildO0DefaultPipeline(Level::O0)
                                       : passes.buildPerModuleDefaultPipeline(
                                             mode == BuildMode::ReleaseFast ? Level::O3 : Level::O2);
    if (options.findsRaces) {
        for (llvm::Function& function : module) {
            if (!function.isDeclaration() && !function.hasFnAttribute(llvm::Attribute::Naked)) {
                function.addFnAttr(llvm::Attribute::SanitizeThread);
            }
        }
        pipeline.addPass(llvm::ModuleThreadSanitizerPass());
        pipeline.addPass(llvm::createModuleToFunctionPassAdaptor(llvm::ThreadSanitizerPass()));
    }
    pipeline.run(module, modules);
}

/// The errors that LLVM finds in inline assembly.
struct AssemblyErrors {
    const llvm::Module& module;
    std::string text{};
};

class AssemblyHandler : public llvm::DiagnosticHandler {
public:
    explicit AssemblyHandler(AssemblyErrors& errors) : errors(errors) {}

    bool handleDiagnostics(const llvm::DiagnosticInfo& information) override {
        if (information.getSeverity() != llvm::DS_Error) {
            return true;
        }
        uint64_t cookie = 0;
        std::string message;
        if (const auto* source = llvm::dyn_cast<llvm::DiagnosticInfoSrcMgr>(&information)) {
            cookie = source->getLocCookie();
            message = source->getSMDiag().getMessage().str();
        } else {
            if (const auto* inlined = llvm::dyn_cast<llvm::DiagnosticInfoInlineAsm>(&information)) {
                cookie = inlined->getLocCookie();
            }
            llvm::raw_string_ostream stream(message);
            llvm::DiagnosticPrinterRawOStream printer(stream);
            information.print(printer);
        }
        const llvm::NamedMDNode* places = errors.module.getNamedMetadata(assemblyPlaces);
        if (places != nullptr && cookie > 0 && cookie <= places->getNumOperands()) {
            const auto* place = llvm::cast<llvm::MDString>(places->getOperand(static_cast<unsigned>(cookie - 1))->getOperand(0));
            message = std::format("in the assembly at {}: {}", std::string_view(place->getString()), message);
        }
        if (errors.text.find(message) == std::string::npos) { // Code can be there several times.
            errors.text += (errors.text.empty() ? "" : "\n") + message;
        }
        return true;
    }

private:
    AssemblyErrors& errors;
};

} // namespace

std::unique_ptr<llvm::TargetMachine> createTarget(const TargetOptions& options, std::string& problem) {
    static const bool isReady = [] {
        llvm::InitializeAllTargetInfos();
        llvm::InitializeAllTargets();
        llvm::InitializeAllTargetMCs();
        llvm::InitializeAllAsmPrinters();
        llvm::InitializeAllAsmParsers();
        return true;
    }();
    static_cast<void>(isReady);
    const llvm::Triple triple(options.triple.empty() ? llvm::sys::getDefaultTargetTriple()
                                                     : llvm::Triple::normalize(options.triple));
    if (triple.getArch() != llvm::Triple::x86_64 && triple.getArch() != llvm::Triple::aarch64) {
        problem = std::format("the target '{}' is not supported; use x86_64 or aarch64", triple.str());
        return nullptr;
    }
    const llvm::Target* target = llvm::TargetRegistry::lookupTarget(triple, problem);
    if (target == nullptr) {
        return nullptr;
    }
    const auto level = options.mode == BuildMode::Debug         ? llvm::CodeGenOptLevel::None
                       : options.mode == BuildMode::ReleaseSafe ? llvm::CodeGenOptLevel::Default
                                                                : llvm::CodeGenOptLevel::Aggressive;
    // The oldest processors that systems still support.
    const char* processor = triple.isX86() ? "x86-64" : triple.isOSDarwin() ? "apple-m1" : "generic";
    llvm::TargetOptions machineOptions;
    machineOptions.UseInitArray = true; // Systems do not run the older `.ctors` any more.
    machineOptions.FunctionSections = true;
    machineOptions.DataSections = true;
    return std::unique_ptr<llvm::TargetMachine>(target->createTargetMachine(
        triple, processor, "", machineOptions, hasNoSystem(triple) ? llvm::Reloc::Static : llvm::Reloc::PIC_, std::nullopt, level));
}

std::unique_ptr<llvm::Module> generate(const Program& program, llvm::LLVMContext& context,
                                       const MakeBridges& makeBridges, llvm::TargetMachine& target,
                                       const TargetOptions& options, std::string& problem) {
    Generator generator(program, context, target, options);
    std::unique_ptr<llvm::Module> module = generator.run();
    std::string mistakes;
    llvm::raw_string_ostream stream(mistakes);
    if (llvm::verifyModule(*module, &stream)) {
        problem = "it made code that is not valid\n" + mistakes;
        return nullptr;
    }
    const CallWriter& calls = generator.neededCalls();
    std::unique_ptr<llvm::Module> bridges = makeBridges(calls.isEmpty() ? "" : calls.text(), calls.usesHeaders(), problem);
    if (!problem.empty()) {
        return nullptr;
    }
    if (bridges != nullptr) {
        llvm::StringSet<> names;
        for (const llvm::Function& function : *bridges) {
            if (function.getName().starts_with(bridgePrefix)) {
                names.insert(function.getName());
            }
        }
        // Clang writes the same system in another way, such as macosx15 for darwin24.
        bridges->setTargetTriple(module->getTargetTriple());
        if (llvm::Linker::linkModules(*module, std::move(bridges))) {
            problem = "the functions for C could not be added";
            return nullptr;
        }
        for (const auto& name : names) {
            if (llvm::Function* function = module->getFunction(name.getKey()); !function->isDeclaration()) {
                function->setVisibility(llvm::GlobalValue::DefaultVisibility);
                function->setLinkage(llvm::GlobalValue::InternalLinkage);
            }
        }
        generator.finishCalls(*module);
    }
    optimize(*module, target, options);
    return module;
}

struct TypeLayouts::Parts {
    llvm::LLVMContext context;
    std::unique_ptr<llvm::TargetMachine> target;
    std::unique_ptr<Generator> generator;
    std::map<const Type*, bool> known; ///< Whether a type has a layout. False while that is being found out.

    bool hasLayout(const Type* type) {
        if (type == nullptr) {
            return false;
        }
        if (const auto [found, isNew] = known.try_emplace(type, false); !isNew) {
            return found->second;
        }
        const auto isFine = [this](const Type* part) { return hasLayout(part); };
        const bool result = [&] {
            switch (type->kind) {
            case TypeKind::Bool:
            case TypeKind::Integer:
            case TypeKind::Float:
            case TypeKind::Character:
            case TypeKind::Pointer:
            case TypeKind::Slice:
            case TypeKind::Function:
            case TypeKind::Capturing:
            case TypeKind::InterfacePointer: return true;
            case TypeKind::Array:
            case TypeKind::Vector: return type->length < unknownLength && isFine(type->element);
            case TypeKind::Optional: return isFine(type->element);
            case TypeKind::Result: return (!hasValue(type->element) || isFine(type->element)) && isFine(type->failure);
            case TypeKind::Struct: {
                const StructInfo& info = *type->structure;
                return !info.isAbstract && !info.isOpaque && info.state == State::Done && (!info.isForeign || info.isPlaced) &&
                       std::ranges::all_of(info.fields, isFine, &Field::type);
            }
            case TypeKind::Enum: {
                const EnumInfo& info = *type->enumeration;
                return !info.isAbstract && isFine(info.tag) &&
                       std::ranges::all_of(info.variants, [&](const Variant& variant) { return std::ranges::all_of(variant.payload, isFine); });
            }
            default: return false;
            }
        }();
        return known[type] = result;
    }
};

TypeLayouts::TypeLayouts(const Program& program, const TargetOptions& options) : parts(std::make_unique<Parts>()) {
    std::string problem;
    parts->target = createTarget(options, problem);
    if (parts->target != nullptr) {
        parts->generator = std::make_unique<Generator>(program, parts->context, *parts->target, options);
    }
}

TypeLayouts::~TypeLayouts() = default;

std::optional<TypeLayouts::Layout> TypeLayouts::of(const Type* type) {
    return parts->generator != nullptr && parts->hasLayout(type) ? std::optional(parts->generator->layoutOf(type)) : std::nullopt;
}

uint64_t TypeLayouts::flagOffset(const Type* type) { return parts->generator->partOffset(type, type->is(TypeKind::Result) ? 2 : 1); }

uint64_t TypeLayouts::errorOffset(const Type* type) { return parts->generator->partOffset(type, 1); }

uint64_t TypeLayouts::payloadOffset(const Type* type, const Variant& variant, size_t item) {
    return parts->generator->payloadOffset(type, variant, static_cast<unsigned>(item));
}

uint64_t TypeLayouts::offsetOf(const Type* type, size_t field) { return parts->generator->fieldOffset(type, static_cast<unsigned>(field)); }

bool writeObject(llvm::Module& module, llvm::TargetMachine& target, const std::string& path,
                 std::string& problem) {
    std::error_code failure;
    llvm::raw_fd_ostream stream(path, failure, llvm::sys::fs::OF_None);
    if (failure) {
        problem = std::format("cannot write '{}': {}", path, failure.message());
        return false;
    }
    llvm::legacy::PassManager passes;
    if (target.addPassesToEmitFile(passes, stream, nullptr, llvm::CodeGenFileType::ObjectFile)) {
        problem = "this target cannot write object files";
        return false;
    }
    // Inline assembly is read only now.
    AssemblyErrors errors{module, {}};
    module.getContext().setDiagnosticHandler(std::make_unique<AssemblyHandler>(errors));
    passes.run(module);
    stream.close();
    if (!errors.text.empty()) {
        problem = errors.text;
        return false;
    }
    if (stream.has_error()) {
        problem = std::format("cannot write '{}': {}", path, stream.error().message());
        stream.clear_error();
        return false;
    }
    return true;
}

} // namespace crucio
