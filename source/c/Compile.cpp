#include "c/Compile.h"

#include "Library.h"

#include <clang/CodeGen/CodeGenAction.h>
#include <clang/Driver/Compilation.h>
#include <clang/Driver/Driver.h>
#include <clang/Driver/Job.h>
#include <clang/Frontend/CompilerInstance.h>
#include <clang/Frontend/FrontendActions.h>
#include <clang/Frontend/TextDiagnosticPrinter.h>
#include <clang/Frontend/Utils.h>
#include <llvm/ADT/ScopeExit.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/Path.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Target/TargetMachine.h>

namespace crucio {

bool isCppSource(const std::string& path) {
    const llvm::StringRef ending = llvm::sys::path::extension(path);
    return ending == ".cpp" || ending == ".cc" || ending == ".cxx" || ending == ".mm";
}

bool isObjectiveC(const std::string& path) {
    const llvm::StringRef ending = llvm::sys::path::extension(path);
    return ending == ".m" || ending == ".mm";
}

bool isAssembly(const std::string& path) {
    const llvm::StringRef ending = llvm::sys::path::extension(path);
    return ending == ".s" || ending == ".S";
}

bool isCSource(const std::string& path) {
    return llvm::sys::path::extension(path) == ".c" || isCppSource(path) || isObjectiveC(path) || isAssembly(path);
}

namespace {

/// Makes an object file out of assembly. `text` has gone through the
/// preprocessor.
bool assemble(const std::string& text, const std::string& name, const std::string& triple, const std::string& output, std::string& messages) {
    TargetOptions options;
    options.triple = triple;
    const std::unique_ptr<llvm::TargetMachine> target = createTarget(options, messages);
    if (target == nullptr) {
        return false;
    }
    llvm::LLVMContext context;
    llvm::Module module(name, context);
    module.setTargetTriple(target->getTargetTriple());
    module.setDataLayout(target->createDataLayout());
    module.setModuleInlineAsm(text);
    return writeObject(module, *target, output, messages);
}

/// Finds out which files Clang reads, those of the system included.
class ReadFiles : public clang::DependencyCollector {
public:
    bool needSystemDependencies() override { return true; }
};

/// Compiles `source`, which may be one of `extraFiles` in the virtual folder.
/// `readFiles` gets the paths of all files that were read for that.
bool compileFile(const std::string& source, const COptions& options, const std::vector<std::string>& flags,
                 const std::string& output, std::string& messages,
                 const std::vector<std::pair<std::string, std::string>>& extraFiles = {},
                 std::vector<std::string>* readFiles = nullptr) {
    std::vector<std::string> arguments = clangCommand(options);
    arguments.insert(arguments.end(), flags.begin(), flags.end());
    if (isCppSource(source)) {
        arguments.push_back("-std=c++23"); // The default is older for Windows.
    }
    if (isObjectiveC(source) && llvm::Triple(options.triple).isOSDarwin()) {
        arguments.push_back("-fobjc-arc"); // Xcode does the same for new projects.
    }
    if (isAssembly(source)) {
        arguments.insert(arguments.end(), {"-E", "-P", "-x", "assembler-with-cpp", source});
    } else {
        arguments.insert(arguments.end(), {"-ffunction-sections", "-fdata-sections", "-c", source, "-o", output});
    }
    std::vector<const char*> pointers;
    for (const std::string& argument : arguments) {
        pointers.push_back(argument.c_str());
    }

    llvm::raw_string_ostream stream(messages);
    clang::DiagnosticOptions diagnosticOptions;
    clang::TextDiagnosticPrinter printer(stream, diagnosticOptions);
    const auto diagnostics = llvm::makeIntrusiveRefCnt<clang::DiagnosticsEngine>(
        llvm::makeIntrusiveRefCnt<clang::DiagnosticIDs>(), diagnosticOptions, &printer, false);
    const auto files = createFileSystem(options, extraFiles);
    if (source.ends_with(".s")) { // Only `.S` has directives for the preprocessor.
        const auto text = files->getBufferForFile(source);
        if (!text) {
            stream << "cannot read '" << source << "'\n";
            return false;
        }
        if (readFiles != nullptr) {
            readFiles->push_back(source);
        }
        return assemble((*text)->getBuffer().str(), source, options.triple, output, messages);
    }
    clang::driver::Driver driver(arguments[0], options.triple, *diagnostics, "crucio", files);
    const std::unique_ptr<clang::driver::Compilation> compilation(driver.BuildCompilation(pointers));
    if (compilation == nullptr || compilation->containsError() || diagnostics->hasErrorOccurred()) {
        return false;
    }
    for (const clang::driver::Command& job : compilation->getJobs()) {
        // The first argument, -cc1, says which part of Clang runs.
        const llvm::ArrayRef<const char*> all = job.getArguments();
        if (all.empty() || llvm::StringRef(all[0]) != "-cc1") {
            stream << "cannot run '" << job.getExecutable() << "' for this file\n";
            return false;
        }
        auto invocation = std::make_shared<clang::CompilerInvocation>();
        if (!clang::CompilerInvocation::CreateFromArgs(*invocation, all.drop_front(), *diagnostics)) {
            return false;
        }
        clang::CompilerInstance compiler(std::move(invocation));
        compiler.setVirtualFileSystem(files);
        compiler.createDiagnostics(&printer, false);
        const auto seen = std::make_shared<ReadFiles>();
        if (readFiles != nullptr) {
            compiler.addDependencyCollector(seen);
        }
        const llvm::scope_exit report([&] {
            if (readFiles != nullptr) {
                readFiles->insert(readFiles->end(), seen->getDependencies().begin(), seen->getDependencies().end());
            }
        });
        if (isAssembly(source)) {
            compiler.getFrontendOpts().OutputFile = output;
            clang::PrintPreprocessedAction print;
            if (!compiler.ExecuteAction(print)) {
                return false;
            }
            continue;
        }
        clang::EmitObjAction emit;
        if (!compiler.ExecuteAction(emit)) {
            return false;
        }
    }
    if (!isAssembly(source)) {
        return true;
    }
    // The text is where the object file goes now.
    const auto text = llvm::MemoryBuffer::getFile(output);
    if (!text) {
        stream << "cannot read '" << output << "'\n";
        return false;
    }
    return assemble((*text)->getBuffer().str(), source, options.triple, output, messages);
}

} // namespace

bool compileInternal(const std::string& source, const COptions& options, const std::vector<std::string>& flags,
                     const std::string& output, std::string& messages) {
    return compileFile(std::string(virtualFolder) + "/" + source, options, flags, output, messages);
}

namespace {

/// The flags for Clang that depend on what is built.
std::vector<std::string> flagsFor(const COptions& options, const TargetOptions& target) {
    std::vector<std::string> flags;
    switch (target.mode) {
    case BuildMode::Debug: flags = {"-O0", "-g"}; break;
    case BuildMode::ReleaseSafe: flags = {"-O2"}; break;
    case BuildMode::ReleaseFast: flags = {"-O3", "-DNDEBUG"}; break;
    }
    if (target.hasDebugInfo) {
        flags.push_back("-g");
    }
    if (target.findsRaces) {
        flags.push_back("-fsanitize=thread");
    }
    if (target.kind != OutputKind::Executable && llvm::Triple(options.triple).getOS() != llvm::Triple::UnknownOS && !llvm::StringRef(options.triple).contains("windows")) {
        flags.push_back("-fPIC");
    }
    if (target.kind == OutputKind::SharedLibrary) {
        flags.push_back("-fvisibility=hidden");
    }
    return flags;
}

} // namespace

std::vector<std::string> commandForC(const COptions& options, const TargetOptions& target) {
    std::vector<std::string> command = clangCommand(options);
    const std::vector<std::string> flags = flagsFor(options, target);
    command.insert(command.end(), flags.begin(), flags.end());
    return command;
}

bool compileC(const std::string& source, bool isQuiet, const COptions& options, const TargetOptions& target,
              const std::string& output, std::string& messages, std::vector<std::string>& readFiles) {
    std::vector<std::string> flags = flagsFor(options, target);
    if (isQuiet) {
        flags.push_back("-w");
    }
    return compileFile(source, options, flags, output, messages, {}, &readFiles);
}

bool compileRuntime(const COptions& options, const std::string& output, std::string& messages) {
    if (llvm::Triple(options.triple).getOS() == llvm::Triple::UnknownOS) {
        return compileFile(std::string(virtualFolder) + "/runtime.c", options, {"-O2", "-fno-builtin"}, output, messages,
                           {{"runtime.c", std::string(windowsRuntime) + bareRuntime}});
    }
    const char* const text = llvm::Triple(options.triple).isMacOSX() ? macosRuntime : windowsRuntime;
    return compileFile(std::string(virtualFolder) + "/runtime.c", options, {"-O2"}, output, messages, {{"runtime.c", text}});
}

bool compileDebugger(const COptions& options, const std::string& output, std::string& messages) {
    return compileFile(std::string(virtualFolder) + "/debugger.c", options, {"-O2", "-fno-stack-protector"}, output, messages,
                       {{"debugger.c", debuggerRuntime}});
}

} // namespace crucio
