#include "c/LinuxLibrary.h"

#include "Library.h"
#include "backend/Linker.h"
#include "c/Archives.h"
#include "c/Compile.h"

#include <llvm/ADT/ScopeExit.h>
#include <llvm/ADT/StringExtras.h>
#include <llvm/ADT/StringSet.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/Path.h>
#include <llvm/Support/SHA256.h>
#include <llvm/Support/Threading.h>
#include <llvm/Support/thread.h>
#include <llvm/TargetParser/Triple.h>

#include <atomic>
#include <iostream>
#include <mutex>
#include <vector>

namespace crucio {

namespace {

/// Changes whenever the same sources are compiled in another way, so that old
/// results are not used again.
constexpr llvm::StringRef recipe = "2 " LLVM_VERSION_STRING;

/// The files that belong into the library. A file for one processor takes the
/// place of the general one with the same name.
std::vector<std::string> sourcesFor(llvm::StringRef processor) {
    llvm::StringSet<> replaced;
    std::vector<std::string> sources;
    const auto forEachSource = [](const auto& visit) {
        for (const auto& [name, text] : linuxFiles()) {
            const llvm::StringRef ending = llvm::sys::path::extension(name);
            if (ending == ".c" || ending == ".s" || ending == ".S") {
                visit(llvm::StringRef(name));
            }
        }
    };
    const auto processorOf = [](llvm::StringRef name) {
        const llvm::StringRef folder = llvm::sys::path::filename(llvm::sys::path::parent_path(name));
        return folder == "x86_64" || folder == "aarch64" ? folder : "";
    };
    forEachSource([&](llvm::StringRef name) {
        if (processorOf(name) == processor) {
            const llvm::StringRef folder = llvm::sys::path::parent_path(llvm::sys::path::parent_path(name));
            replaced.insert((folder + "/" + llvm::sys::path::stem(name)).str());
        }
    });
    forEachSource([&](llvm::StringRef name) {
        const llvm::StringRef own = processorOf(name);
        const bool isLibrary = name.starts_with("musl/src/") || name.starts_with("builtins/");
        // The long numbers of x86 exist only there.
        const bool isForeign = processor != "x86_64" && name.starts_with("builtins/") && (name.contains("xf") || name.contains("xc3"));
        if (isLibrary && !isForeign && (own == processor || (own.empty() && !replaced.contains(name.drop_back(2))))) {
            sources.push_back(name.str());
        }
    });
    return sources;
}

std::vector<std::string> flagsFor(llvm::StringRef name, const std::string& processor) {
    const std::string folder = std::string(virtualFolder) + "/linux/";
    std::vector<std::string> flags = {"-w", "-O2", "-fno-stack-protector", "-fomit-frame-pointer", "-fno-asynchronous-unwind-tables"};
    if (processor == "aarch64") {
        flags.push_back("-mno-outline-atomics");
    }
    if (name.starts_with("builtins/") || name == "runtime.c") {
        flags.insert(flags.end(), {"-std=c11", "-fno-builtin", "-DCRT_HAS_128BIT", "-DCOMPILER_RT_HAS_FLOAT16", "-fvisibility=hidden"});
        return flags;
    }
    flags.insert(flags.end(), {"-std=c99", "-ffreestanding", "-frounding-math", "-fno-strict-aliasing", "-D_XOPEN_SOURCE=700"});
    // In this order the headers inside of musl hide those for everyone.
    for (const std::string& path : {"musl/arch/" + processor, std::string("musl/arch/generic"), std::string("musl/src/include"),
                                    std::string("musl/src/internal"), "musl/bits/" + processor, std::string("musl/include")}) {
        flags.push_back("-I" + folder + path);
    }
    return flags;
}

/// Compiles all files at once on all processors.
bool compileAll(std::vector<std::string> sources, const llvm::Triple& triple, const std::string& processor,
                const std::string& folder, std::vector<std::pair<std::string, std::string>>& objects, std::string& problem) {
    for (const std::string& source : sources) {
        std::string name = source;
        std::ranges::replace(name, '/', '.');
        objects.emplace_back(name + ".o", folder + "/" + name + ".o");
    }
    sources.emplace_back("runtime.c");
    objects.emplace_back("crucio.o", folder + "/crucio.o");
    COptions options{.triple = triple.str(), .sysroot = {}, .includePaths = {}, .defines = {}, .isSelfContained = true};
    options.isLibraryItself = true;
    std::atomic<size_t> next = 0;
    std::mutex lock;
    const auto work = [&] {
        for (size_t i = next++; i < sources.size(); i = next++) {
            std::string messages;
            if (!compileInternal("linux/" + sources[i], options, flagsFor(sources[i], processor), objects[i].second, messages)) {
                const std::scoped_lock guard(lock);
                problem += sources[i] + "\n" + messages;
                next = sources.size();
            }
        }
    };
    linuxFiles(); // Before several threads ask for them.
    clangHeaders();
    std::vector<llvm::thread> threads;
    for (unsigned i = 1; i < llvm::hardware_concurrency().compute_thread_count(); ++i) {
        // The default is too small for Clang on some systems.
        threads.emplace_back(std::optional<unsigned>(8u << 20), work);
    }
    work();
    for (llvm::thread& thread : threads) {
        thread.join();
    }
    return problem.empty();
}

} // namespace

bool findLinuxLibrary(const llvm::Triple& triple, LinuxLibrary& library, std::string& problem) {
    const std::string processor = triple.isAArch64() ? "aarch64" : "x86_64";
    llvm::SHA256 hash;
    hash.update(recipe);
    hash.update(linuxRuntime);
    hash.update(llvm::ArrayRef(reinterpret_cast<const uint8_t*>(packedLinux.bytes), packedLinux.packedSize));
    const std::string id = llvm::toHex(hash.final(), true).substr(0, 16);

    llvm::SmallString<128> folder;
    if (!llvm::sys::path::cache_directory(folder)) {
        llvm::sys::path::system_temp_directory(false, folder);
    }
    llvm::sys::path::append(folder, "crucio", "linux-" + processor + "-" + id);
    library.start = (folder + "/start.o").str();
    library.library = (folder + "/libc.a").str();
    if (llvm::sys::fs::exists(library.start) && llvm::sys::fs::exists(library.library)) {
        return true;
    }

    std::cerr << "compiling the C library for Linux on " << processor << ", which happens only once\n";
    // In a folder of its own that gets its real name when it is complete, so
    // that several compilers can do this at the same time.
    const std::string parent = llvm::sys::path::parent_path(folder).str();
    llvm::SmallString<128> unfinished;
    std::error_code failure = llvm::sys::fs::create_directories(parent);
    if (!failure) {
        failure = llvm::sys::fs::createUniqueDirectory(parent + "/unfinished", unfinished);
    }
    if (failure) {
        problem = "cannot write to '" + parent + "': " + failure.message();
        return false;
    }
    const llvm::scope_exit cleanup([&] { llvm::sys::fs::remove_directories(unfinished); });
    const std::string objectFolder = (unfinished + "/objects").str();
    if (failure = llvm::sys::fs::create_directory(objectFolder); failure) {
        problem = failure.message();
        return false;
    }
    std::vector<std::string> sources = sourcesFor(processor);
    sources.emplace_back("musl/crt/rcrt1.c");
    std::vector<std::pair<std::string, std::string>> objects;
    if (!compileAll(sources, triple, processor, objectFolder, objects, problem)) {
        return false;
    }
    const std::string start = objects[sources.size() - 1].second;
    objects.erase(objects.begin() + static_cast<ptrdiff_t>(sources.size()) - 1);
    if (failure = llvm::sys::fs::rename(start, unfinished + "/start.o"); failure) {
        problem = failure.message();
        return false;
    }
    if (!makeArchive(objects, (unfinished + "/libc.a").str(), triple, problem)) {
        return false;
    }
    llvm::sys::fs::remove_directories(objectFolder);
    failure = llvm::sys::fs::rename(unfinished, folder);
    if (failure && !llvm::sys::fs::exists(library.library)) { // Someone else was not faster.
        problem = "cannot write '" + folder.str().str() + "': " + failure.message();
        return false;
    }
    return true;
}

} // namespace crucio
