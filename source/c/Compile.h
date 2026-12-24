#pragma once

#include "backend/CodeGenerator.h"
#include "c/Clang.h"

#include <string>

namespace crucio {

/// Whether a path names a C, C++, Objective-C or assembly file, by its ending.
bool isCSource(const std::string& path);
bool isCppSource(const std::string& path);
bool isObjectiveC(const std::string& path); ///< Also together with C++.
bool isAssembly(const std::string& path);

/// Compiles a C, C++ or Objective-C file to an object file inside this process.
/// Returns false if that fails. `messages` gets errors, and warnings unless `isQuiet`.
/// `readFiles` gets the paths of the file and all headers. A shared library shows only the names that
/// the file itself marks for that.
bool compileC(const std::string& source, bool isQuiet, const COptions& options, const TargetOptions& target,
              const std::string& output, std::string& messages, std::vector<std::string>& readFiles);

/// What `compileC` tells Clang about every file. The same command and the same files
/// give the same result.
std::vector<std::string> commandForC(const COptions& options, const TargetOptions& target);

/// Makes an object file out of assembly that has gone through the preprocessor.
bool assemble(const std::string& text, const std::string& name, const std::string& triple, const std::string& output, std::string& messages);

/// The same as `compileC` for a file in the virtual folder, with these flags for Clang.
bool compileInternal(const std::string& source, const COptions& options, const std::vector<std::string>& flags,
                     const std::string& output, std::string& messages);

/// Compiles the functions that programs for Windows need and that its C library
/// lacks, or that programs for macOS or without an operating system need.
bool compileRuntime(const COptions& options, const std::string& output, std::string& messages);

/// Compiles the part of the debugger that becomes a part of the program.
bool compileDebugger(const COptions& options, const std::string& output, std::string& messages);

} // namespace crucio
