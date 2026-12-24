#pragma once

namespace crucio {

struct LibraryModule {
    const char* name; ///< As it is imported: `std.console`.
    const char* text;
};

/// The modules of `library/std`. The last one has no name.
extern const LibraryModule libraryModules[];

/// The text of `library/core.cru`.
extern const char* const coreSource;

/// The text of `runtime/windows.c`.
extern const char* const windowsRuntime;
/// More of that for programs without an operating system.
extern const char* const bareRuntime;
/// The text of `runtime/macos.c`.
extern const char* const macosRuntime;
/// The text of `runtime/linux.c`.
extern const char* const linuxRuntime;
/// The text of `runtime/glibc.c`.
extern const char* const glibcRuntime;
/// The text of `runtime/android.c`.
extern const char* const androidRuntime;
/// The text of `runtime/debugger.c`.
extern const char* const debuggerRuntime;

} // namespace crucio
