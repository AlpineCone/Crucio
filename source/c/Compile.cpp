#include "c/Compile.h"

#include <clang/CodeGen/CodeGenAction.h>
#include <clang/Driver/Compilation.h>
#include <clang/Driver/Driver.h>
#include <clang/Driver/Job.h>
#include <clang/Frontend/CompilerInstance.h>
#include <clang/Frontend/TextDiagnosticPrinter.h>
#include <llvm/Support/Path.h>
#include <llvm/Support/raw_ostream.h>

namespace crucio {

bool isCppSource(const std::string& path) {
    const llvm::StringRef ending = llvm::sys::path::extension(path);
    return ending == ".cpp" || ending == ".cc" || ending == ".cxx";
}

bool isCSource(const std::string& path) { return llvm::sys::path::extension(path) == ".c" || isCppSource(path); }

bool compileC(const std::string& source, const COptions& options, BuildMode mode, const std::string& output,
              std::string& messages) {
    std::vector<std::string> arguments = clangCommand(options);
    switch (mode) {
    case BuildMode::Debug: arguments.insert(arguments.end(), {"-O0", "-g"}); break;
    case BuildMode::ReleaseSafe: arguments.push_back("-O2"); break;
    case BuildMode::ReleaseFast: arguments.insert(arguments.end(), {"-O3", "-DNDEBUG"}); break;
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
    const auto files = createFileSystem();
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

} // namespace crucio
