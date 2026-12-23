#pragma once

#include "backend/CodeGenerator.h"
#include "c/Clang.h"

#include <string>

namespace crucio {

/// Whether a path names a C, C++ or assembly file, by its ending.
bool isCSource(const std::string& path);
bool isCppSource(const std::string& path);
bool isAssembly(const std::string& path);

/// Compiles a C or C++ file to an object file inside this process. Returns false
/// if that fails. `messages` gets errors and warnings. A shared library shows
/// only the names that the file itself marks for that.
bool compileC(const std::string& source, const COptions& options, const TargetOptions& target,
              const std::string& output, std::string& messages);

/// The same for a file in the virtual folder, with these flags for Clang.
bool compileInternal(const std::string& source, const COptions& options, const std::vector<std::string>& flags,
                     const std::string& output, std::string& messages);

/// Compiles the functions that programs for Windows need and that its C library
/// lacks, or that programs for macOS or without an operating system need.
bool compileRuntime(const COptions& options, const std::string& output, std::string& messages);

/// Compiles the part of the debugger that becomes a part of the program.
bool compileDebugger(const COptions& options, const std::string& output, std::string& messages);

} // namespace crucio
