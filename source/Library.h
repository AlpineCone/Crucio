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

} // namespace crucio
