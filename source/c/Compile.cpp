#include "c/Compile.h"

#include <clang/CodeGen/CodeGenAction.h>
#include <clang/Driver/Compilation.h>
#include <clang/Driver/Driver.h>
#include <clang/Driver/Job.h>
#include <clang/Frontend/CompilerInstance.h>
#include <clang/Frontend/TextDiagnosticPrinter.h>
#include <llvm/Support/Path.h>
#include <llvm/Support/raw_ostream.h>

/// The text of `runtime/windows.c`.
extern const char* const windowsRuntime;

namespace crucio {

bool isCppSource(const std::string& path) {
    const llvm::StringRef ending = llvm::sys::path::extension(path);
    return ending == ".cpp" || ending == ".cc" || ending == ".cxx";
}

bool isCSource(const std::string& path) { return llvm::sys::path::extension(path) == ".c" || isCppSource(path); }

namespace {

/// Compiles `source`, which may be one of `extraFiles` in the virtual folder.
bool compileFile(const std::string& source, const COptions& options, const std::vector<std::string>& flags,
                 const std::string& output, std::string& messages,
                 const std::vector<std::pair<std::string, std::string>>& extraFiles = {}) {
    std::vector<std::string> arguments = clangCommand(options);
    arguments.insert(arguments.end(), flags.begin(), flags.end());
    if (isCppSource(source)) {
        arguments.push_back("-std=c++23"); // The default is older for Windows.
    }
    arguments.insert(arguments.end(),
                     {"-ffunction-sections", "-fdata-sections", "-c", source, "-o", output});
    std::vector<const char*> pointers;
    for (const std::string& argument : arguments) {
        pointers.push_back(argument.c_str());
    }

    llvm::raw_string_ostream stream(messages);
    clang::DiagnosticOptions diagnosticOptions;
    clang::TextDiagnosticPrinter printer(stream, diagnosticOptions);
    const auto diagnostics = llvm::makeIntrusiveRefCnt<clang::DiagnosticsEngine>(
        llvm::makeIntrusiveRefCnt<clang::DiagnosticIDs>(), diagnosticOptions, &printer, false);
    const auto files = createFileSystem(extraFiles);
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
        clang::EmitObjAction emit;
        if (!compiler.ExecuteAction(emit)) {
            return false;
        }
    }
    return true;
}

} // namespace

bool compileC(const std::string& source, const COptions& options, BuildMode mode, const std::string& output,
              std::string& messages) {
    switch (mode) {
    case BuildMode::Debug: return compileFile(source, options, {"-O0", "-g"}, output, messages);
    case BuildMode::ReleaseSafe: return compileFile(source, options, {"-O2"}, output, messages);
    case BuildMode::ReleaseFast: return compileFile(source, options, {"-O3", "-DNDEBUG"}, output, messages);
    }
    return false;
}

bool compileWindowsRuntime(const COptions& options, const std::string& output, std::string& messages) {
    return compileFile(std::string(virtualFolder) + "/runtime.c", options, {"-O2"}, output, messages,
                       {{"runtime.c", windowsRuntime}});
}

} // namespace crucio
